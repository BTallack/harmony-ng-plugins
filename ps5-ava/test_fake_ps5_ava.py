#!/usr/bin/env python3
"""End-to-end host test of ps5-ava against a fake AVA1 (ps5upload) PS5 server.

Usage: test_fake_ps5_ava.py <ps5_ava binary> <work dir>
Uses only Python 3 stdlib + scripts/fake_ws.py helpers.
"""
import hashlib
import hmac
import json
import os
import secrets
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]

P25519 = (1 << 255) - 19
A25519 = 486662

# -------------------------------------------------------------------------
# Pure-Python Crypto Helpers (CRC32C, ChaCha20-Poly1305, X25519, Elligator2)
# -------------------------------------------------------------------------
def _make_crc32c_table():
    tbl = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ 0x82F63B78 if (c & 1) else (c >> 1)
        tbl.append(c)
    return tbl

CRC_TBL = _make_crc32c_table()

def crc32c(data: bytes) -> int:
    c = 0xFFFFFFFF
    for b in data:
        c = (c >> 8) ^ CRC_TBL[(c ^ b) & 0xFF]
    return c ^ 0xFFFFFFFF

def _rotl32(v, n):
    return ((v << n) | (v >> (32 - n))) & 0xFFFFFFFF

def _qr(st, a, b, c, d):
    st[a] = (st[a] + st[b]) & 0xFFFFFFFF; st[d] = _rotl32(st[d] ^ st[a], 16)
    st[c] = (st[c] + st[d]) & 0xFFFFFFFF; st[b] = _rotl32(st[b] ^ st[c], 12)
    st[a] = (st[a] + st[b]) & 0xFFFFFFFF; st[d] = _rotl32(st[d] ^ st[a], 8)
    st[c] = (st[c] + st[d]) & 0xFFFFFFFF; st[b] = _rotl32(st[b] ^ st[c], 7)

def chacha20_block(key, counter, nonce):
    init = [0x61707865, 0x3320646E, 0x79622D32, 0x6B206574]
    init += list(struct.unpack('<8I', key)) + [counter] + list(struct.unpack('<3I', nonce))
    st = list(init)
    for _ in range(10):
        _qr(st, 0, 4, 8, 12); _qr(st, 1, 5, 9, 13); _qr(st, 2, 6, 10, 14); _qr(st, 3, 7, 11, 15)
        _qr(st, 0, 5, 10, 15); _qr(st, 1, 6, 11, 12); _qr(st, 2, 7, 8, 13); _qr(st, 3, 4, 9, 14)
    return struct.pack('<16I', *[(st[i] + init[i]) & 0xFFFFFFFF for i in range(16)])

def chacha20_xor(key, counter, nonce, data):
    out = bytearray()
    for off in range(0, len(data), 64):
        blk = chacha20_block(key, counter, nonce)
        counter += 1
        chunk = data[off:off + 64]
        out.extend(bytes(a ^ b for a, b in zip(chunk, blk)))
    return bytes(out)

def poly1305_mac(otk, msg):
    r = int.from_bytes(otk[:16], 'little') & 0x0FFFFFFC0FFFFFFC0FFFFFFC0FFFFFFF
    s = int.from_bytes(otk[16:32], 'little')
    p = (1 << 130) - 5
    acc = 0
    for off in range(0, len(msg), 16):
        n = int.from_bytes(msg[off:off + 16] + b'\x01', 'little')
        acc = ((acc + n) * r) % p
    return ((acc + s) & ((1 << 128) - 1)).to_bytes(16, 'little')

def aead_seal(key, n_u64, aad, pt):
    nonce = b'\x00\x00\x00\x00' + struct.pack('<Q', n_u64)
    otk = chacha20_block(key, 0, nonce)[:32]
    ct = chacha20_xor(key, 1, nonce, pt)
    pad_a = b'\x00' * ((16 - len(aad) % 16) % 16)
    pad_c = b'\x00' * ((16 - len(ct) % 16) % 16)
    tag = poly1305_mac(otk, aad + pad_a + ct + pad_c + struct.pack('<QQ', len(aad), len(ct)))
    return ct + tag

def aead_open(key, n_u64, aad, ct_and_tag):
    nonce = b'\x00\x00\x00\x00' + struct.pack('<Q', n_u64)
    ct, tag = ct_and_tag[:-16], ct_and_tag[-16:]
    otk = chacha20_block(key, 0, nonce)[:32]
    pad_a = b'\x00' * ((16 - len(aad) % 16) % 16)
    pad_c = b'\x00' * ((16 - len(ct) % 16) % 16)
    calc = poly1305_mac(otk, aad + pad_a + ct + pad_c + struct.pack('<QQ', len(aad), len(ct)))
    if not hmac.compare_digest(calc, tag):
        raise ValueError('bad AEAD tag')
    return chacha20_xor(key, 1, nonce, ct)

def x25519(scalar_bytes, u_bytes):
    k = bytearray(scalar_bytes)
    k[0] &= 248
    k[31] &= 127
    k[31] |= 64
    k_int = int.from_bytes(k, 'little')
    u = int.from_bytes(u_bytes, 'little') & ((1 << 255) - 1)
    x2, z2, x3, z3, swap = 1, 0, u, 1, 0
    for pos in range(254, -1, -1):
        bit = (k_int >> pos) & 1
        swap ^= bit
        if swap:
            x2, x3 = x3, x2
            z2, z3 = z3, z2
        swap = bit
        A = (x2 + z2) % P25519; AA = (A * A) % P25519
        B = (x2 - z2) % P25519; BB = (B * B) % P25519
        E = (AA - BB) % P25519
        C = (x3 + z3) % P25519; D = (x3 - z3) % P25519
        DA = (D * A) % P25519; CB = (C * B) % P25519
        x3 = pow(DA + CB, 2, P25519)
        z3 = (u * pow(DA - CB, 2, P25519)) % P25519
        x2 = (AA * BB) % P25519
        z2 = (E * (AA + 121665 * E)) % P25519
    if swap:
        x2, x3 = x3, x2
        z2, z3 = z3, z2
    return ((x2 * pow(z2, P25519 - 2, P25519)) % P25519).to_bytes(32, 'little')

def x25519_pub(sk):
    return x25519(sk, (9).to_bytes(32, 'little'))

def elligator2_curve25519(hidden32: bytes) -> bytes:
    r = int.from_bytes(hidden32, 'little') & ((1 << 254) - 1)
    w = (-A25519 * pow(1 + 2 * r * r, P25519 - 2, P25519)) % P25519
    rhs = (w * w * w + A25519 * w * w + w) % P25519
    leg = pow(rhs, (P25519 - 1) // 2, P25519)
    u = w if leg in (0, 1) else (-w - A25519) % P25519
    return u.to_bytes(32, 'little')

# Quick sanity verify of pure-Python Elligator2 against vectors/cpace.txt row 2 (code=123456)
_h_test = bytes.fromhex(
    "1f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8"
    "ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8"
)
assert elligator2_curve25519(
    hashlib.blake2b(b"AVA1 CPace" + _h_test + b"123456", digest_size=32).digest()
).hex() == "22113b7d556feb3b87372ab5ff25b941476bf1a58bec8f8f71983d3a622a593e"

def blake2b_64(data: bytes) -> bytes:
    return hashlib.blake2b(data, digest_size=64).digest()

def hmac_blake2b(key: bytes, data: bytes) -> bytes:
    ipad = bytes(b ^ 0x36 for b in key) + b'\x36' * (128 - len(key))
    opad = bytes(b ^ 0x5C for b in key) + b'\x5c' * (128 - len(key))
    return blake2b_64(opad + blake2b_64(ipad + data))

def hkdf2(ck: bytes, ikm: bytes):
    tk = hmac_blake2b(ck, ikm)
    o1 = hmac_blake2b(tk, b'\x01')
    o2 = hmac_blake2b(tk, o1 + b'\x02')
    return o1, o2

# -------------------------------------------------------------------------
# AVA1 Responder (Noise XX + CPace + MgmtText RPCs)
# -------------------------------------------------------------------------
TYPE_HS1, TYPE_HS2, TYPE_HS3, TYPE_WELCOME = 1, 2, 3, 4
TYPE_PAIR_CONFIRM, TYPE_PAIR_RESULT = 5, 6
TYPE_PING, TYPE_PONG, TYPE_ERROR, TYPE_BYE = 9, 10, 11, 12
TYPE_PAIR_PAKE_CLIENT, TYPE_PAIR_PAKE_SERVER = 13, 14
TYPE_RPC_REQUEST, TYPE_RPC_RESPONSE = 0x60, 0x61

def dec_bytes(buf, pos):
    n = struct.unpack_from('<I', buf, pos)[0]
    pos += 4
    return buf[pos:pos + n], pos + n

def enc_bytes(b: bytes) -> bytes:
    return struct.pack('<I', len(b)) + b

def enc_str(s: str) -> bytes:
    b = s.encode()
    return struct.pack('<H', len(b)) + b

def enc_mgmt_text(text: str, more=None) -> bytes:
    out = enc_bytes(text.encode())
    if more is None:
        return out + struct.pack('<H', 0)
    return out + struct.pack('<HHI', 1, 1, 1) + bytes([1 if more else 0])

def dec_mgmt_text(buf: bytes):
    if not buf:
        return '', 0
    b, pos = dec_bytes(buf, 0)
    return b.decode(), 0

class FakeAvaServer:
    def __init__(self, port: int):
        self.port = port
        self.s_sec = secrets.token_bytes(32)
        self.s_pub = x25519_pub(self.s_sec)
        self.paired_keys = set()
        self.pair_code = "482913"
        self.rpcs = []
        self.pings_rx = 0
        self.hs3_seen = 0
        self.lock = threading.Lock()
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', port))
        self.srv.listen(8)
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def _accept_loop(self):
        while True:
            try:
                sock, _ = self.srv.accept()
            except OSError:
                break
            threading.Thread(target=self._serve, args=(sock,), daemon=True).start()

    def _recv_exact(self, sock, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = sock.recv(n - len(buf))
            if not chunk:
                raise EOFError()
            buf.extend(chunk)
        return bytes(buf)

    def _recv_frame(self, sock, keyed, recv_key, recv_ctr):
        hdr = self._recv_exact(sock, 16)
        assert hdr[:2] == b'A1'
        ftype, flags, ch, blen, crc = struct.unpack('<BBIII', hdr[2:])
        assert crc == crc32c(hdr[:12])
        body = self._recv_exact(sock, blen)
        if keyed:
            assert flags & 1
            body = aead_open(recv_key, recv_ctr[0], hdr[:12], body)
            recv_ctr[0] += 1
        return ftype, flags, ch, body

    def _send_frame(self, sock, ftype, flags, ch, body, keyed, send_key, send_ctr):
        if keyed:
            flags |= 1
            blen = len(body) + 16
        else:
            blen = len(body)
        hdr12 = b'A1' + struct.pack('<BBII', ftype, flags, ch, blen)
        hdr = hdr12 + struct.pack('<I', crc32c(hdr12))
        if keyed:
            payload = aead_seal(send_key, send_ctr[0], hdr12, body)
            send_ctr[0] += 1
        else:
            payload = body
        sock.sendall(hdr + payload)

    def _serve(self, sock):
        try:
            sock.settimeout(10.0)
            # 1. Recv Hs1
            ftype, _, _, body = self._recv_frame(sock, False, None, None)
            assert ftype == TYPE_HS1
            m1, _ = dec_bytes(body, 0)

            pname = b"Noise_XX_25519_ChaChaPoly_BLAKE2b"
            h = pname + b'\x00' * (64 - len(pname))
            ck = h
            h = blake2b_64(h + b"AVA1 v1")

            re = m1[:32]
            h = blake2b_64(h + re)
            _hello_p = m1[32:]
            h = blake2b_64(h + _hello_p)

            # 2. Send Hs2
            e_sec = secrets.token_bytes(32)
            e_pub = x25519_pub(e_sec)
            h = blake2b_64(h + e_pub)
            ck, tk = hkdf2(ck, x25519(e_sec, re))
            k = tk[:32]
            n = 0

            s_ct = aead_seal(k, n, h, self.s_pub)
            n += 1
            h = blake2b_64(h + s_ct)
            ck, tk = hkdf2(ck, x25519(self.s_sec, re))
            k = tk[:32]
            n = 0

            nonce_s = secrets.token_bytes(16)
            commit = hashlib.blake2b(nonce_s, digest_size=32).digest()
            sid = secrets.token_bytes(16)
            name_b = "FakePS5".encode()
            ext1 = struct.pack('<HIH', 1, 2 + len(name_b), len(name_b)) + name_b
            si_bytes = struct.pack('<HQ', 1, 2) + sid + commit + struct.pack('<H', 1) + ext1
            si_ct = aead_seal(k, n, h, si_bytes)
            n += 1
            h = blake2b_64(h + si_ct)

            m2 = e_pub + s_ct + si_ct
            hs2_body = enc_bytes(m2) + struct.pack('<H', 0)
            self._send_frame(sock, TYPE_HS2, 0, 0, hs2_body, False, None, None)

            # 3. Recv Hs3
            ftype, _, _, body = self._recv_frame(sock, False, None, None)
            with self.lock:
                self.hs3_seen += 1
            assert ftype == TYPE_HS3
            m3, _ = dec_bytes(body, 0)
            rs_ct = m3[:48]
            h_before = h
            h = blake2b_64(h + rs_ct)
            rs = aead_open(k, n, h_before, rs_ct)
            n += 1
            ck, tk = hkdf2(ck, x25519(e_sec, rs))
            k = tk[:32]
            n = 0
            ci_ct = m3[48:]
            h_before = h
            h = blake2b_64(h + ci_ct)
            _ci = aead_open(k, n, h_before, ci_ct)

            c2s, s2c = hkdf2(ck, b'')
            c2s, s2c = c2s[:32], s2c[:32]
            recv_key = hashlib.blake2b(b"AVA1 lane\x00\x00" + b'\x00' * 32, key=c2s, digest_size=32).digest()
            send_key = hashlib.blake2b(b"AVA1 lane\x00\x00" + b'\x00' * 32, key=s2c, digest_size=32).digest()
            send_ctr = [0]
            recv_ctr = [0]

            with self.lock:
                knows = 1 if rs in self.paired_keys else 0
            wel = bytes([knows]) + nonce_s + struct.pack('<H', 0)
            self._send_frame(sock, TYPE_WELCOME, 0, 0, wel, True, send_key, send_ctr)

            pake_k = None
            paired = bool(knows)
            while True:
                ftype, _, ch, body = self._recv_frame(sock, True, recv_key, recv_ctr)
                if ftype == TYPE_BYE:
                    break
                if ftype == TYPE_PING:
                    with self.lock:
                        self.pings_rx += 1
                    self._send_frame(sock, TYPE_PONG, 0, 0, body, True, send_key, send_ctr)
                    continue
                if ftype == TYPE_PAIR_PAKE_CLIENT:
                    yc = body[:32]
                    d = hashlib.blake2b(b"AVA1 CPace" + h + self.pair_code.encode(), digest_size=32).digest()
                    g = elligator2_curve25519(d)
                    xs = secrets.token_bytes(32)
                    ys = x25519(xs, g)
                    shared = x25519(xs, yc)
                    pake_k = hashlib.blake2b(b"AVA1 CPace K" + h + shared + yc + ys, digest_size=32).digest()
                    self._send_frame(sock, TYPE_PAIR_PAKE_SERVER, 0, ch, ys + b'\x00\x00', True, send_key, send_ctr)
                elif ftype == TYPE_PAIR_CONFIRM:
                    mac_cli = body[:32]
                    want = hashlib.blake2b(b"client" + h, key=pake_k, digest_size=32).digest()
                    if hmac.compare_digest(mac_cli, want):
                        with self.lock:
                            self.paired_keys.add(rs)
                        paired = True
                        mac_srv = hashlib.blake2b(b"server" + h, key=pake_k, digest_size=32).digest()
                        res = b'\x01' + mac_srv + b'\x00\x00'
                    else:
                        res = b'\x00' + b'\x00' * 32 + b'\x00\x00'
                    self._send_frame(sock, TYPE_PAIR_RESULT, 0, ch, res, True, send_key, send_ctr)
                    if not paired:
                        break
                elif ftype == TYPE_RPC_REQUEST:
                    if not paired:
                        self._send_frame(sock, TYPE_RPC_RESPONSE, 0, ch,
                                         struct.pack('<HI', 1, 0) + b'\x00\x00', True, send_key, send_ctr)
                        continue
                    method = struct.unpack_from('<H', body, 0)[0]
                    rbody, _ = dec_bytes(body, 2)
                    txt, _ = dec_mgmt_text(rbody)
                    with self.lock:
                        self.rpcs.append((method, txt))
                    status = 0
                    if method == 1:  # node.info
                        resp_b = enc_str("1.0") + enc_str("PS5") + enc_str("FakePS5") + struct.pack('<H', 0)
                    elif method == 51:  # app.list
                        resp_b = enc_mgmt_text(json.dumps({
                            "apps": [{"title_id": "PPSA01234", "title_name": "Astro's Playroom"}]
                        }), more=0)
                    elif method == 56:  # app.db_query
                        resp_b = enc_mgmt_text(json.dumps({
                            "apps": [{"title_id": "PPSA09876", "title_name": "YouTube"}],
                            "more": False
                        }))
                    elif method == 57:  # proc.focus
                        resp_b = enc_mgmt_text(json.dumps({
                            "ok": True,
                            "focus_app_id": 24600,
                            "apps": [{"title_id": "PPSA01234", "app_id": 24600}]
                        }))
                    elif method in (50, 52, 53, 80, 125):
                        resp_b = enc_mgmt_text('{"ok":true}')
                    else:
                        status = 6
                        resp_b = b'unknown method'
                    rpc_resp = struct.pack('<H', status) + enc_bytes(resp_b) + struct.pack('<H', 0)
                    self._send_frame(sock, TYPE_RPC_RESPONSE, 0, ch, rpc_resp, True, send_key, send_ctr)
        except (EOFError, OSError, AssertionError, ValueError):
            pass
        finally:
            try:
                sock.close()
            except OSError:
                pass

def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p

port = free_port()
srv = FakeAvaServer(port)

p = Plugin(BIN, WORK, 'ps5-ava')
try:
    # 1. Wrong 6-digit code fails cleanly
    p.clear_status()
    p.send('pair', action='start_pair', host='127.0.0.1', port=port)
    st = p.status()
    check('start_pair returns pin stage', st and st.get('ok') and st.get('stage') == 'pin')

    p.clear_status()
    p.send('pair', action='finish_pair', host='127.0.0.1', port=port, pin='000000')
    st = p.status()
    check('wrong 6-digit code rejected', st and (not st.get('ok')) and st.get('stage') == 'error')

    # 2. Valid 6-digit code pairs & persists peer key
    p.clear_status()
    p.send('pair', action='start_pair', host='127.0.0.1', port=port)
    st = p.status()
    check('second start_pair returns pin stage', st and st.get('ok') and st.get('stage') == 'pin')

    p.clear_status()
    p.send('pair', action='finish_pair', host='127.0.0.1', port=port, pin='482913')
    st = p.status()
    check('valid 6-digit CPace pairing succeeds', st and st.get('ok') and st.get('stage') == 'done')

    # 3. Direct title launch, name-resolved launch, KillCurrent, Browser, Toast, Standby
    p.send('launch:PPSA01234', host='127.0.0.1', port=port)
    p.send('launch:YouTube', host='127.0.0.1', port=port)
    p.send('KillCurrent', host='127.0.0.1', port=port)
    p.send('Browser', host='127.0.0.1', port=port)
    p.send('toast:Hello "PS5"', host='127.0.0.1', port=port)
    p.send('Status', host='127.0.0.1', port=port)
    p.send('Standby', host='127.0.0.1', port=port)

    wait_for(lambda: any(m == 80 for m, _ in srv.rpcs), timeout=5.0)
    time.sleep(0.1)

    methods = [m for m, _ in srv.rpcs]
    check('direct PPSA launch sent', (50, '{"title_id":"PPSA01234"}') in srv.rpcs)
    check('app.list and app.db_query queried', 51 in methods and 56 in methods)
    check('name-resolved launch sent', (50, '{"title_id":"PPSA09876"}') in srv.rpcs)
    check('proc.focus queried for KillCurrent', 57 in methods)
    check('KillCurrent sent app.lifecycle kill', (53, '{"action":"kill","app_id":24600}') in srv.rpcs)
    check('Browser RPC sent', 52 in methods)
    check('Toast JSON escaped and sent', any(m == 125 and 'Hello \\"PS5\\"' in b for m, b in srv.rpcs))
    check('Status queried node.info', 1 in methods)
    check('Standby RPC sent', (80, '{"action":"standby"}') in srv.rpcs)

    # 4. Reconnect without re-pairing & already-paired start_pair
    p.send('launch:PPSA01234', host='127.0.0.1', port=port)
    check('reconnect after Standby succeeds',
          wait_for(lambda: srv.rpcs.count((50, '{"title_id":"PPSA01234"}')) == 2, timeout=5.0))

    p.clear_status()
    p.send('pair', action='start_pair', host='127.0.0.1', port=port)
    st = p.status()
    check('already paired start_pair returns done', st and st.get('ok') and st.get('stage') == 'done')

    # 5. Server identity mismatch must abort BEFORE sending Hs3
    p.send('Disconnect', host='127.0.0.1', port=port)
    time.sleep(0.1)
    rogue_port = free_port()
    rogue = FakeAvaServer(rogue_port)
    p.send('launch:PPSA01234', host='127.0.0.1', port=rogue_port)
    time.sleep(0.3)
    check('aborts before Hs3 on server key mismatch', rogue.hs3_seen == 0 and len(rogue.rpcs) == 0)
finally:
    p.stop()

if failures:
    print(f'[!] {len(failures)} check(s) failed: {failures}')
    sys.exit(1)
print('[+] ps5-ava fake PS5 E2E tests passed')
