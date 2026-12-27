#!/usr/bin/env python3
"""End-to-end host test for ps5-remote against a Python fake PS5 console.

Exercises real OpenSSL + pure-Python secp256k1 cryptography against BearSSL C
code across:
  1. Hub pin_display pairing (SRC3/RES3 + /sie/ps5/rp/sess/rgst + wrong PIN 0x80108b09)
  2. PowerOn (UDP WAKEUP -> standby->awake discovery transition + login PIN 0x04/0x8004/0x05)
  3. DualSense buttons, press/repeat/release holds, and 600ms auto-release deadline
  4. GoHome (ctrl 0x14), text:<str> OSK (ctrl 0x23/0x24)
  5. Liberate port probe skip vs full macro execution
  6. Idle timeout session auto-disconnect & PowerOff (ctrl 0x50 goto_bed)
"""
import base64
import ctypes
import hashlib
import hmac
import json
import os
import re
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
import fake_ws  # noqa: E402

# ---------------------------------------------------------------------------
# Load PS5 key tables from ps5_crypto.h so there is a single source of truth
# ---------------------------------------------------------------------------
CRYPTO_H = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'ps5_crypto.h')
with open(CRYPTO_H, 'r', encoding='utf-8') as _f:
    _CRYPTO_SRC = _f.read()


def _extract_table(name):
    m = re.search(rf'{name}\[512\]\s*=\s*\{{(.*?)\}};', _CRYPTO_SRC, re.S)
    assert m, f'missing {name} in ps5_crypto.h'
    return bytes(int(x, 16) for x in re.findall(r'0x[0-9a-fA-F]+', m.group(1)))


KEYS_0 = _extract_table('PS5_KEYS_0')
KEYS_1 = _extract_table('PS5_KEYS_1')
KEYS_A = _extract_table('PS5_KEYS_A')
KEYS_B = _extract_table('PS5_KEYS_B')
RPCRYPT_HMAC_KEY = bytes([
    0x46, 0x46, 0x87, 0xb3, 0x49, 0xca, 0x8c, 0xe8,
    0x59, 0xc5, 0x27, 0x0f, 0x5d, 0x7a, 0x69, 0xd6,
])

# ---------------------------------------------------------------------------
# Pure-Python secp256k1 & OpenSSL libcrypto ctypes wrappers
# ---------------------------------------------------------------------------
_P = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEFFFFFC2F
_N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
_G = (
    0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798,
    0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8,
)


def _ec_add(p, q):
    if p is None:
        return q
    if q is None:
        return p
    if p[0] == q[0]:
        if (p[1] + q[1]) % _P == 0:
            return None
        lam = (3 * p[0] * p[0] * pow(2 * p[1], -1, _P)) % _P
    else:
        lam = ((q[1] - p[1]) * pow(q[0] - p[0], -1, _P)) % _P
    rx = (lam * lam - p[0] - q[0]) % _P
    ry = (lam * (p[0] - rx) - p[1]) % _P
    return (rx, ry)


def _ec_mul(k, p):
    res = None
    add = p
    while k:
        if k & 1:
            res = _ec_add(res, add)
        add = _ec_add(add, add)
        k >>= 1
    return res


def secp256k1_keygen():
    d = int.from_bytes(os.urandom(32), 'big') % (_N - 1) + 1
    x, y = _ec_mul(d, _G)
    return d, b'\x04' + x.to_bytes(32, 'big') + y.to_bytes(32, 'big')


def secp256k1_shared(priv_d, peer_pub):
    assert len(peer_pub) == 65 and peer_pub[0] == 4
    px = int.from_bytes(peer_pub[1:33], 'big')
    py = int.from_bytes(peer_pub[33:65], 'big')
    sx, _ = _ec_mul(priv_d, (px, py))
    return sx.to_bytes(32, 'big')


_libcrypto = ctypes.CDLL('libcrypto.so.3')
_libcrypto.EVP_CIPHER_CTX_new.restype = ctypes.c_void_p
_libcrypto.EVP_aes_128_cfb128.restype = ctypes.c_void_p
_libcrypto.EVP_aes_128_ecb.restype = ctypes.c_void_p
_libcrypto.EVP_aes_128_gcm.restype = ctypes.c_void_p


def aes128_cfb128(key, iv, data, encrypt=True):
    if not data:
        return b''
    ctx = _libcrypto.EVP_CIPHER_CTX_new()
    try:
        fn = _libcrypto.EVP_EncryptInit_ex if encrypt else _libcrypto.EVP_DecryptInit_ex
        assert fn(ctypes.c_void_p(ctx), ctypes.c_void_p(_libcrypto.EVP_aes_128_cfb128()),
                  None, key, iv) == 1
        out = ctypes.create_string_buffer(len(data) + 16)
        outlen = ctypes.c_int(0)
        upfn = _libcrypto.EVP_EncryptUpdate if encrypt else _libcrypto.EVP_DecryptUpdate
        assert upfn(ctypes.c_void_p(ctx), out, ctypes.byref(outlen), data, len(data)) == 1
        return out.raw[:outlen.value]
    finally:
        _libcrypto.EVP_CIPHER_CTX_free(ctypes.c_void_p(ctx))


def aes128_ecb_block(key, block16):
    ctx = _libcrypto.EVP_CIPHER_CTX_new()
    try:
        assert _libcrypto.EVP_EncryptInit_ex(ctypes.c_void_p(ctx), ctypes.c_void_p(_libcrypto.EVP_aes_128_ecb()),
                                             None, key, None) == 1
        _libcrypto.EVP_CIPHER_CTX_set_padding(ctypes.c_void_p(ctx), 0)
        out = ctypes.create_string_buffer(32)
        outlen = ctypes.c_int(0)
        assert _libcrypto.EVP_EncryptUpdate(ctypes.c_void_p(ctx), out, ctypes.byref(outlen), block16, 16) == 1
        return out.raw[:16]
    finally:
        _libcrypto.EVP_CIPHER_CTX_free(ctypes.c_void_p(ctx))


def aes128_gmac4(key, iv16, data):
    ctx = _libcrypto.EVP_CIPHER_CTX_new()
    try:
        EVP_CTRL_GCM_SET_IVLEN = 0x9
        EVP_CTRL_GCM_GET_TAG = 0x10
        assert _libcrypto.EVP_CipherInit_ex(ctypes.c_void_p(ctx), ctypes.c_void_p(_libcrypto.EVP_aes_128_gcm()),
                                            None, None, None, 1) == 1
        assert _libcrypto.EVP_CIPHER_CTX_ctrl(ctypes.c_void_p(ctx), EVP_CTRL_GCM_SET_IVLEN, 16, None) == 1
        assert _libcrypto.EVP_CipherInit_ex(ctypes.c_void_p(ctx), None, None, key, iv16, 1) == 1
        outlen = ctypes.c_int(0)
        assert _libcrypto.EVP_EncryptUpdate(ctypes.c_void_p(ctx), None, ctypes.byref(outlen), data, len(data)) == 1
        assert _libcrypto.EVP_EncryptFinal_ex(ctypes.c_void_p(ctx), None, ctypes.byref(outlen)) == 1
        tag = ctypes.create_string_buffer(16)
        assert _libcrypto.EVP_CIPHER_CTX_ctrl(ctypes.c_void_p(ctx), EVP_CTRL_GCM_GET_TAG, 4, tag) == 1
        return tag.raw[:4]
    finally:
        _libcrypto.EVP_CIPHER_CTX_free(ctypes.c_void_p(ctx))


def rpcrypt_crypt(bright, ambassador, counter, data, encrypt=True):
    iv = hmac.new(RPCRYPT_HMAC_KEY, ambassador + counter.to_bytes(8, 'big'), hashlib.sha256).digest()
    return aes128_cfb128(bright, iv, data, encrypt=encrypt)


def counter_add(base16, v):
    out = bytearray(base16)
    i = 0
    while i < 16 and v:
        r = out[i] + v
        out[i] = r & 0xFF
        v = r >> 8
        i += 1
    return bytes(out)


class GKCrypt:
    def __init__(self, index, handshake_key, ecdh_secret):
        data = b'\x01' + bytes([index, 0]) + handshake_key + b'\x01\x00'
        digest = hmac.new(ecdh_secret, data, hashlib.sha256).digest()
        self.key_base = digest[:16]
        self.iv = digest[16:32]
        md = hashlib.sha256(self.key_base + self.iv).digest()
        self.key_gmac0 = bytes(a ^ b for a, b in zip(md[:16], md[16:32]))

    def crypt(self, key_pos, buf):
        pre = key_pos % 16
        blk = key_pos // 16
        out = bytearray(buf)
        off = 0
        while off < len(out):
            ks = aes128_ecb_block(self.key_base, counter_add(self.iv, blk))
            blk += 1
            start = pre if off == 0 else 0
            chunk = min(len(out) - off, 16 - start)
            for i in range(chunk):
                out[off + i] ^= ks[start + i]
            off += chunk
        return bytes(out)

    def gmac(self, key_pos, data):
        idx = (key_pos - 1 if key_pos > 0 else 0) // 45000
        if idx == 0:
            gkey = self.key_gmac0
        else:
            md = hashlib.sha256(self.key_gmac0 + counter_add(self.iv, idx * 44910)).digest()
            gkey = bytes(a ^ b for a, b in zip(md[:16], md[16:32]))
        return aes128_gmac4(gkey, counter_add(self.iv, key_pos // 16), data)


# Minimal protobuf encode/decode for Takion Big/Bang/StreamInfo/ControllerConn/Heartbeat/Disconnect
def pb_varint(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def pb_field_varint(num, v):
    return pb_varint((num << 3) | 0) + pb_varint(v)


def pb_field_bytes(num, data):
    return pb_varint((num << 3) | 2) + pb_varint(len(data)) + data


def pb_parse_fields(buf):
    pos, fields = 0, {}
    while pos < len(buf):
        def read_v():
            nonlocal pos
            v, sh = 0, 0
            while True:
                b = buf[pos]
                pos += 1
                v |= (b & 0x7F) << sh
                if not (b & 0x80):
                    return v
                sh += 7
        tag = read_v()
        num, wt = tag >> 3, tag & 7
        if wt == 0:
            fields[num] = read_v()
        elif wt == 2:
            l = read_v()
            fields[num] = buf[pos:pos + l]
            pos += l
        elif wt == 1:
            pos += 8
        elif wt == 5:
            pos += 4
    return fields


# History event decoder matching ps5_proto.h
HIST_CODE_NAME = {
    0x88: 'Cross', 0x89: 'Circle', 0x8a: 'Square', 0x8b: 'Triangle',
    0x82: 'Left', 0x83: 'Right', 0x80: 'Up', 0x81: 'Down',
    0x84: 'L1', 0x85: 'R1', 0x86: 'L2', 0x87: 'R2',
}
HIST_TWO_BYTE = {
    0xae: ('PS', True), 0x8e: ('PS', False),
    0xac: ('Options', True), 0x8c: ('Options', False),
}


class FakePS5:
    def __init__(self, disc_port=29302, sess_port=29295, stream_port=29296, probe_port=29021):
        self.disc_port = disc_port
        self.sess_port = sess_port
        self.stream_port = stream_port
        self.probe_port = probe_port
        self.pin = 12345678
        self.account_id = b'\x08\x07\x06\x05\x04\x03\x02\x01'  # CAcGBQQDAgE=
        self.regist_key = '0a1b2c3d'
        self.morning = bytes.fromhex('00112233445566778899aabbccddeeff')
        self.login_pin = '4321'
        self.require_login_pin = True
        self.awake = True

        self.events = []
        self.button_seq_seen = None
        self.buttons_history = []
        self.ctrl_conn = None
        self.probe_enabled = False
        self.probe_sock = None
        self.ctrl_delay_s = 0.0  # slows the handshake so commands arrive while it runs
        self.stop_flag = False
        self.lock = threading.Lock()

        self.udp_disc = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_disc.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.udp_disc.bind(('127.0.0.1', self.disc_port))

        self.udp_reg = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_reg.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.udp_reg.bind(('127.0.0.1', self.sess_port))

        self.tcp_sess = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.tcp_sess.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.tcp_sess.bind(('127.0.0.1', self.sess_port))
        self.tcp_sess.listen(8)

        self.udp_tak = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_tak.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.udp_tak.bind(('127.0.0.1', self.stream_port))

        self.pending_rc = None
        # 64-byte session ID pushes Takion BIG over 1400 bytes (must stay unfragmented <= mtu 1454)
        self.pending_session_id = b'TEST_SESSION_ID_1234567890_LONG_PS5_SESSION_ID_0123456789ABCDEFG'
        self.tak_gk_remote = None  # key index 2 (client -> console)
        self.tak_gk_local = None   # key index 3 (console -> client)
        self.tak_tag_local = 0xAABBCCDD
        self.tak_seq_local = 0x1000
        self.tak_peer = None

    def set_probe_open(self, open_it):
        if open_it and self.probe_sock is None:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.settimeout(0.05)
            s.bind(('127.0.0.1', self.probe_port))
            s.listen(4)
            self.probe_sock = s
            t = threading.Thread(target=self._accept_probe, args=(s,), daemon=True)
            self.probe_thread = t
            t.start()
        elif not open_it and self.probe_sock is not None:
            s = self.probe_sock
            self.probe_sock = None
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                s.close()
            except OSError:
                pass
            if getattr(self, 'probe_thread', None):
                self.probe_thread.join(timeout=1.0)
                self.probe_thread = None

    def _accept_probe(self, s):
        while not self.stop_flag and self.probe_sock is s:
            try:
                c, _ = s.accept()
                c.close()
            except socket.timeout:
                continue
            except OSError:
                break

    def start(self):
        for fn in (self._disc_loop, self._reg_search_loop, self._tcp_loop, self._tak_loop):
            threading.Thread(target=fn, daemon=True).start()

    def stop(self):
        self.stop_flag = True
        self.set_probe_open(False)
        for s in (self.udp_disc, self.udp_reg, self.tcp_sess, self.udp_tak):
            try:
                s.close()
            except OSError:
                pass

    def _disc_loop(self):
        while not self.stop_flag:
            try:
                data, addr = self.udp_disc.recvfrom(1024)
            except OSError:
                break
            if data.startswith(b'SRCH'):
                if self.awake:
                    reply = b'HTTP/1.1 200 Ok\nhost-name:FakePS5\n\x00'
                else:
                    reply = b'HTTP/1.1 620 Server Standby\nhost-name:FakePS5\n\x00'
                self.udp_disc.sendto(reply, addr)
            elif data.startswith(b'WAKEUP'):
                cred_expect = int(self.regist_key, 16)
                txt = data.decode('utf-8', 'ignore')
                m = re.search(r'user-credential:(\d+)', txt)
                with self.lock:
                    self.events.append(('WAKEUP', m.group(1) if m else ''))
                if m and int(m.group(1)) == cred_expect:
                    threading.Timer(0.15, self._wake_up).start()

    def _wake_up(self):
        self.awake = True

    def _reg_search_loop(self):
        while not self.stop_flag:
            try:
                data, addr = self.udp_reg.recvfrom(256)
                if data.startswith(b'SRC3'):
                    self.udp_reg.sendto(b'RES3\x00\x00\x00\x00', addr)
            except OSError:
                break

    def _tcp_loop(self):
        while not self.stop_flag:
            try:
                conn, _ = self.tcp_sess.accept()
            except OSError:
                break
            threading.Thread(target=self._handle_tcp, args=(conn,), daemon=True).start()

    def _handle_tcp(self, conn):
        try:
            buf = b''
            while b'\r\n\r\n' not in buf:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                buf += chunk
            hdr_end = buf.index(b'\r\n\r\n') + 4
            hdr_txt = buf[:hdr_end].decode('utf-8', 'ignore')
            lines = hdr_txt.split('\r\n')
            method, path, _ = lines[0].split(' ', 2)
            hdrs = {}
            for line in lines[1:]:
                if ':' in line:
                    k, v = line.split(':', 1)
                    hdrs[k.strip().lower()] = v.strip()
            cl = int(hdrs.get('content-length', '0'))
            body = buf[hdr_end:]
            while len(body) < cl:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                body += chunk
            body = body[:cl]

            if path == '/sie/ps5/rp/sess/rgst':
                self._handle_rgst(conn, body)
            elif path == '/sie/ps5/rp/sess/init':
                self._handle_init(conn, hdrs)
            elif path == '/sie/ps5/rp/sess/ctrl':
                self._handle_ctrl(conn, hdrs)
        except Exception as e:
            with self.lock:
                self.events.append(('TCP_ERR', str(e)))
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def _handle_rgst(self, conn, body):
        assert len(body) > 0x1e0
        key_0_off = body[0x18D] & 0x1F
        key_1_off = body[0] >> 3
        aeropause = body[0x191:0x191 + 8] + body[0xC7:0xC7 + 8]
        ambassador = bytearray(16)
        for i in range(16):
            k = KEYS_1[i * 0x20 + key_1_off]
            ambassador[i] = ((aeropause[i] - i - 0xD3) & 0xFF) ^ k
        amb = bytes(ambassador)
        bright = bytearray(KEYS_0[i * 0x20 + key_0_off] for i in range(16))
        bright[12] ^= (self.pin >> 24) & 0xFF
        bright[13] ^= (self.pin >> 16) & 0xFF
        bright[14] ^= (self.pin >> 8) & 0xFF
        bright[15] ^= self.pin & 0xFF
        bright = bytes(bright)

        inner = rpcrypt_crypt(bright, amb, 0, body[0x1e0:], encrypt=False).decode('utf-8', 'ignore')
        acct_b64 = base64.b64encode(self.account_id).decode()
        if acct_b64 not in inner or 'Client-Type:' not in inner:
            resp = (b'HTTP/1.1 403 Forbidden\r\nRP-Application-Reason: 0x80108b09\r\n'
                    b'Content-Length: 0\r\nConnection: close\r\n\r\n')
            conn.sendall(resp)
            return

        rk_hex = self.regist_key.encode().hex()
        plain_resp = (
            f'PS5-RegistKey: {rk_hex}\r\n'
            f'RP-Key: {self.morning.hex()}\r\n'
            f'PS5-Nickname: FakePS5\r\n'
        ).encode()
        enc_resp = rpcrypt_crypt(bright, amb, 0, plain_resp, encrypt=True)
        http = (
            f'HTTP/1.1 200 OK\r\nContent-Length: {len(enc_resp)}\r\nConnection: close\r\n\r\n'
        ).encode() + enc_resp
        conn.sendall(http)
        with self.lock:
            self.events.append(('RGST_OK', rk_hex))

    def _handle_init(self, conn, hdrs):
        expected_rk = self.regist_key.encode().hex()
        if hdrs.get('rp-registkey', '').lower() != expected_rk.lower():
            conn.sendall(b'HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n')
            return
        nonce = os.urandom(16)
        amb = bytearray(16)
        bright = bytearray(16)
        ka = KEYS_A[(nonce[0] >> 3) * 16:(nonce[0] >> 3) * 16 + 16]
        kb = KEYS_B[(nonce[7] >> 3) * 16:(nonce[7] >> 3) * 16 + 16]
        for i in range(16):
            amb[i] = ((nonce[i] - 0x2D - i) & 0xFF) ^ ka[i]
            bright[i] = (((self.morning[i] + 0x18 + i) & 0xFF) ^ nonce[i]) ^ kb[i]
        self.pending_rc = (bytes(bright), bytes(amb))
        b64 = base64.b64encode(nonce).decode()
        conn.sendall(f'HTTP/1.1 200 OK\r\nRP-Nonce: {b64}\r\nContent-Length: 0\r\n\r\n'.encode())

    def _send_ctrl(self, conn, rc, ctr_out, msg_type, payload):
        if payload:
            enc = rpcrypt_crypt(rc[0], rc[1], ctr_out[0], payload, encrypt=True)
            ctr_out[0] += 1
        else:
            enc = b''
        conn.sendall(struct.pack('>IHH', len(enc), msg_type, 0) + enc)

    def _handle_ctrl(self, conn, hdrs):
        if self.ctrl_delay_s:
            time.sleep(self.ctrl_delay_s)
        rc = self.pending_rc
        ctr_in = [0]
        ctr_out = [0]
        auth = rpcrypt_crypt(rc[0], rc[1], ctr_in[0], base64.b64decode(hdrs['rp-auth']), False); ctr_in[0] += 1
        _did = rpcrypt_crypt(rc[0], rc[1], ctr_in[0], base64.b64decode(hdrs['rp-did']), False); ctr_in[0] += 1
        ost  = rpcrypt_crypt(rc[0], rc[1], ctr_in[0], base64.b64decode(hdrs['rp-ostype']), False); ctr_in[0] += 1
        _br  = rpcrypt_crypt(rc[0], rc[1], ctr_in[0], base64.b64decode(hdrs['rp-startbitrate']), False); ctr_in[0] += 1
        _st  = rpcrypt_crypt(rc[0], rc[1], ctr_in[0], base64.b64decode(hdrs['rp-streamingtype']), False); ctr_in[0] += 1
        assert auth.rstrip(b'\x00').decode() == self.regist_key
        assert ost.startswith(b'Win10')

        srv_type = rpcrypt_crypt(rc[0], rc[1], ctr_out[0], b'\x02' + b'\x00' * 15, True); ctr_out[0] += 1
        srv_b64 = base64.b64encode(srv_type).decode()
        conn.sendall(f'HTTP/1.1 200 OK\r\nRP-Server-Type: {srv_b64}\r\nContent-Length: 0\r\n\r\n'.encode())

        self._send_ctrl(conn, rc, ctr_out, 0x0033, b'\x4a' + self.pending_session_id)
        if self.require_login_pin:
            self._send_ctrl(conn, rc, ctr_out, 0x0004, b'\x00\x00\x00\x00')

        rx = b''
        while not self.stop_flag:
            chunk = conn.recv(4096)
            if not chunk:
                break
            rx += chunk
            while len(rx) >= 8:
                plen, mtype, _ = struct.unpack('>IHH', rx[:8])
                if len(rx) < 8 + plen:
                    break
                payload = rx[8:8 + plen]
                rx = rx[8 + plen:]
                if plen > 0:
                    payload = rpcrypt_crypt(rc[0], rc[1], ctr_in[0], payload, False)
                    ctr_in[0] += 1
                with self.lock:
                    self.events.append(('CTRL', mtype, payload))
                if mtype == 0x8004:
                    ok = (payload.decode('utf-8', 'ignore') == self.login_pin)
                    self._send_ctrl(conn, rc, ctr_out, 0x0005, bytes([0 if ok else 1]))
                elif mtype == 0x00fe:
                    self._send_ctrl(conn, rc, ctr_out, 0x01fe, b'')
                elif mtype == 0x0050:
                    self.awake = False

    def _send_tak_ctrl_data(self, seq_num, channel, pb):
        pkt = bytearray(26 + len(pb))
        pkt[0] = 0
        pkt[1:5] = self.tak_tag_local.to_bytes(4, 'big')
        pkt[13] = 0
        pkt[14] = 1
        pkt[15:17] = (4 + 9 + len(pb)).to_bytes(2, 'big')
        pkt[17:21] = seq_num.to_bytes(4, 'big')
        pkt[21:23] = channel.to_bytes(2, 'big')
        pkt[26:] = pb
        if self.tak_gk_local is not None:
            pkt[5:13] = b'\x00' * 8
            pkt[5:9] = self.tak_gk_local.gmac(0, bytes(pkt))
            pkt[9:13] = (0).to_bytes(4, 'big')
        self.udp_tak.sendto(bytes(pkt), self.tak_peer)

    def _tak_loop(self):
        priv_d, srv_pub = secp256k1_keygen()
        client_tag = 0
        handshake_key = None
        while not self.stop_flag:
            try:
                pkt, addr = self.udp_tak.recvfrom(4096)
            except OSError:
                break
            self.tak_peer = addr
            if not pkt:
                continue
            ptype = pkt[0] & 0x0F
            if ptype == 0 and len(pkt) >= 17:
                if self.tak_gk_remote is not None and pkt[13] in (0, 3):
                    got_mac = pkt[5:9]
                    kpos = int.from_bytes(pkt[9:13], 'big')
                    chk = bytearray(pkt)
                    chk[5:13] = b'\x00' * 8
                    exp_mac = self.tak_gk_remote.gmac(kpos, bytes(chk))
                    assert got_mac == exp_mac, f'GMAC mismatch type={ptype} chunk={pkt[13]} kpos={kpos}'
                chunk = pkt[13]
                clen = int.from_bytes(pkt[15:17], 'big') - 4
                body = pkt[17:17 + clen]
                if chunk == 1:  # INIT
                    client_tag = int.from_bytes(body[0:4], 'big')
                    init_seq = int.from_bytes(body[12:16], 'big')
                    resp = bytearray(17 + 16 + 32)
                    resp[0] = 0
                    resp[1:5] = client_tag.to_bytes(4, 'big')
                    resp[13] = 2
                    resp[15:17] = (4 + 16 + 32).to_bytes(2, 'big')
                    resp[17:21] = self.tak_tag_local.to_bytes(4, 'big')
                    resp[21:25] = (0x19000).to_bytes(4, 'big')
                    resp[25:27] = (0x64).to_bytes(2, 'big')
                    resp[27:29] = (0x64).to_bytes(2, 'big')
                    resp[29:33] = init_seq.to_bytes(4, 'big')
                    resp[33:65] = b'\xCC' * 32
                    self.udp_tak.sendto(bytes(resp), addr)
                elif chunk == 10:  # COOKIE
                    resp = bytearray(17)
                    resp[0] = 0
                    resp[1:5] = client_tag.to_bytes(4, 'big')
                    resp[13] = 11
                    resp[15:17] = (4).to_bytes(2, 'big')
                    self.udp_tak.sendto(bytes(resp), addr)
                elif chunk == 0 and len(body) >= 9 and body[8] == 0:
                    top = pb_parse_fields(body[9:])
                    mtype = top[1]
                    if mtype == 0:  # BIG
                        bp = pb_parse_fields(top[2])
                        assert bp[1] == 12
                        assert bp[2] == self.pending_session_id
                        # Decrypt launch_spec to recover client's handshakeKey
                        ls_enc = base64.b64decode(bp[3])
                        ks = rpcrypt_crypt(self.pending_rc[0], self.pending_rc[1], 0, b'\x00' * len(ls_enc), True)
                        ls_json = bytes(a ^ b for a, b in zip(ls_enc, ks)).rstrip(b'\x00').decode()
                        handshake_key = base64.b64decode(json.loads(ls_json)['handshakeKey'])
                        cli_pub = bp[5]
                        assert hmac.new(handshake_key, cli_pub, hashlib.sha256).digest() == bp[6]
                        sec = secp256k1_shared(priv_d, cli_pub)
                        self.tak_gk_remote = GKCrypt(2, handshake_key, sec)
                        self.tak_gk_local = GKCrypt(3, handshake_key, sec)
                        srv_sig = hmac.new(handshake_key, srv_pub, hashlib.sha256).digest()
                        bang_sub = (pb_field_varint(3, 1) + pb_field_varint(4, 1) +
                                    pb_field_bytes(8, srv_pub) + pb_field_bytes(9, srv_sig))
                        bang_pb = pb_field_varint(1, 1) + pb_field_bytes(3, bang_sub)
                        # Note: BANG sent plaintext before BANG triggers gkcrypt on client, matching real PS5!
                        saved = self.tak_gk_local
                        self.tak_gk_local = None
                        self._send_tak_ctrl_data(self.tak_seq_local, 1, bang_pb)
                        self.tak_seq_local += 1
                        self.tak_gk_local = saved
                        # STREAMINFO sent immediately after BANG
                        sinfo = pb_field_varint(1, 13) + pb_field_bytes(15, pb_field_bytes(2, b'\x00' * 16))
                        self._send_tak_ctrl_data(self.tak_seq_local, 1, sinfo)
                        self.tak_seq_local += 1
                    elif mtype == 21:  # CONTROLLERCONNECTION
                        cc = pb_parse_fields(top[22])
                        with self.lock:
                            self.ctrl_conn = (cc.get(2), cc.get(3))
                    elif mtype == 8:  # DISCONNECT
                        with self.lock:
                            self.events.append(('TAK_DISCONNECT',))
                        self.tak_gk_remote = None
                        self.tak_gk_local = None
            elif ptype == 1 and self.tak_gk_remote is not None and len(pkt) > 12:
                # FEEDBACK_HISTORY: Sony wire format puts newest event at offset 0.
                seq = int.from_bytes(pkt[1:3], 'big')
                ev_count = pkt[3] + 1
                kpos = int.from_bytes(pkt[4:8], 'big')
                got_mac = pkt[8:12]
                chk = bytearray(pkt)
                chk[8:12] = b'\x00' * 4
                assert got_mac == self.tak_gk_remote.gmac(kpos, bytes(chk)), 'feedback history GMAC mismatch'
                plain = self.tak_gk_remote.crypt(kpos + 16, pkt[12:])
                delta = (seq + 1) if self.button_seq_seen is None else ((seq - self.button_seq_seen) & 0xFFFF)
                if 0 < delta < 0x8000:
                    evs = []
                    pos = 0
                    while pos < len(plain):
                        assert plain[pos] == 0x80
                        code = plain[pos + 1]
                        if code in HIST_CODE_NAME:
                            evs.append((HIST_CODE_NAME[code], plain[pos + 2] > 0))
                            pos += 3
                        elif code in HIST_TWO_BYTE:
                            evs.append(HIST_TWO_BYTE[code])
                            pos += 2
                        else:
                            pos += 2
                    assert len(evs) == ev_count, f'event count {len(evs)} != header {ev_count}'
                    newly = list(reversed(evs[:delta])) if delta <= len(evs) else list(reversed(evs))
                    self.button_seq_seen = seq
                    with self.lock:
                        self.buttons_history.extend(newly)
            elif ptype == 6 and self.tak_gk_remote is not None and len(pkt) == 12 + 28:
                kpos = int.from_bytes(pkt[4:8], 'big')
                got_mac = pkt[8:12]
                chk = bytearray(pkt)
                chk[8:12] = b'\x00' * 4
                assert got_mac == self.tak_gk_remote.gmac(kpos, bytes(chk)), 'feedback state GMAC mismatch'
                plain = self.tak_gk_remote.crypt(kpos + 16, pkt[12:])
                assert plain[0] == 0xa0 and plain[27] == 0x01


def main():
    binary, work = sys.argv[1], sys.argv[2]
    ps5 = FakePS5()
    ps5.start()
    dev_file = os.path.join(work, 'devices.json')
    os.makedirs(work, exist_ok=True)
    with open(dev_file, 'w', encoding='utf-8') as f:
        json.dump({'devices': []}, f)
    hub_sock_path = os.path.join(work, 'hub.sock')
    if os.path.exists(hub_sock_path):
        os.unlink(hub_sock_path)
    hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    hub_sock.bind(hub_sock_path)
    hub_sock.settimeout(3.0)
    plg = fake_ws.Plugin(binary, work, 'ps5-remote',
                         env_extra={'HARMONY_DEVICES_FILE': dev_file, 'HARMONY_HUB_SOCKET': hub_sock_path})
    base_cfg = {
        'host': '127.0.0.1',
        'login_pin': ps5.login_pin,
        'idle_timeout_s': 2,
        'probe_port': ps5.probe_port,
    }

    try:
        print('[*] 1. PIN pairing (wrong PIN rejection, stale acct override & valid pairing)')
        # Seed stale wrong acct file + bad trailing-bit base64 in devices.json
        with open(os.path.join(plg.data, 'acct-127.0.0.1.txt'), 'w', encoding='utf-8') as f:
            f.write('AQIDBAUGBwg=\n')
        with open(dev_file, 'w', encoding='utf-8') as f:
            json.dump({'devices': [{'plugin': 'ps5-remote', 'config': {'host': '127.0.0.1', 'account_id': '83zKJVnNfxl='}}]}, f)
        plg.clear_status()
        plg.send('pair', action='finish_pair', host='127.0.0.1', pin='12345678')
        st = plg.status(timeout=5)
        fake_ws.check('non-canonical base64 account_id rejected before network call',
                      st and not st.get('ok') and 'Account ID' in st.get('message', ''))

        # Update devices.json without touching stale acct-127.0.0.1.txt -> devices.json wins
        with open(dev_file, 'w', encoding='utf-8') as f:
            json.dump({'devices': [{'plugin': 'ps5-remote', 'config': {'host': '127.0.0.1', 'account_id': 'CAcGBQQDAgE='}}]}, f)

        plg.clear_status()
        plg.send('pair', action='start_pair', host='127.0.0.1')
        st = plg.status(timeout=4)
        fake_ws.check('start_pair reports pin stage with devices.json account_id',
                      st and st.get('ok') and st.get('stage') == 'pin' and
                      '<PSN Account ID>' not in st.get('message', ''))

        plg.clear_status()
        plg.send('pair', action='finish_pair', host='127.0.0.1', pin='99999999')
        st = plg.status(timeout=5)
        fake_ws.check('wrong PIN rejected (0x80108b09) using devices.json account_id',
                      st and not st.get('ok') and '0x80108b09' in st.get('message', ''))

        plg.clear_status()
        plg.send('pair', action='finish_pair', host='127.0.0.1', pin='12345678')
        st = plg.status(timeout=5)
        fake_ws.check('pairing succeeds via devices.json & syncs acct file',
                      st and st.get('ok') and st.get('stage') == 'done' and
                      st.get('config', {}).get('regist_key') == ps5.regist_key and
                      st.get('config', {}).get('morning') == ps5.morning.hex() and
                      open(os.path.join(plg.data, 'acct-127.0.0.1.txt'), encoding='utf-8').read().strip() == 'CAcGBQQDAgE=')

        print('[*] 2. PowerOn (standby -> awake) + login PIN + DualSense Connect')
        ps5.awake = False
        plg.send('PowerOn', **base_cfg)
        ok_wake = fake_ws.wait_for(lambda: ps5.awake and ps5.ctrl_conn == (1, 6), timeout=6)
        fake_ws.check('PowerOn wakes PS5, answers login PIN, connects DualSense(6)', bool(ok_wake))

        print('[*] 3. Hold press / repeat / release, GoHome once on hold, and text')
        plg.send('Cross', action='press', **base_cfg)
        fake_ws.check('hold press received', fake_ws.wait_for(lambda: ('Cross', True) in ps5.buttons_history, 3))
        time.sleep(0.35)
        plg.send('Cross', action='repeat', **base_cfg)
        time.sleep(0.45)
        fake_ws.check('repeat keeps button held past 750ms window', ('Cross', False) not in ps5.buttons_history)
        fake_ws.check('auto-release fires after hold deadline without repeat',
                      fake_ws.wait_for(lambda: ('Cross', False) in ps5.buttons_history, 2))

        # Explicit press -> short release (<40ms) still holds >=40ms and releases cleanly
        ps5.buttons_history.clear()
        plg.send('Right', action='press', **base_cfg)
        time.sleep(0.01)
        plg.send('Right', action='release', **base_cfg)
        fake_ws.check('short press+release produces paired Down then Up in newest-first order',
                      fake_ws.wait_for(lambda: ps5.buttons_history == [('Right', True), ('Right', False)], 2))

        gohome_before = sum(1 for e in ps5.events if e[0] == 'CTRL' and e[1] == 0x14)
        plg.send('GoHome', action='press', **base_cfg)
        time.sleep(0.05)
        plg.send('GoHome', action='repeat', **base_cfg)
        plg.send('GoHome', action='release', **base_cfg)
        fake_ws.check('GoHome ctrl 0x14 received once even on press/repeat/release',
                      fake_ws.wait_for(lambda: sum(1 for e in ps5.events if e[0] == 'CTRL' and e[1] == 0x14) == gohome_before + 1, 3))

        plg.send('text:hello ps5', **base_cfg)
        fake_ws.check('OSK text + accept ctrl 0x23/0x24 received',
                      fake_ws.wait_for(lambda: any(e[0] == 'CTRL' and e[1] == 0x23 and e[2] == b'hello ps5' for e in ps5.events)
                                       and any(e[0] == 'CTRL' and e[1] == 0x24 for e in ps5.events), 3))

        print('[*] 4. PortCheck reply')
        ps5.set_probe_open(True)
        plg.send('PortCheck', id='pc-open', **base_cfg)
        reply_open = json.loads(hub_sock.recv(1024).decode())
        fake_ws.check('PortCheck replies ok:false when probe_port open',
                      reply_open == {'id': 'pc-open', 'ok': False, 'reason': 'already_liberated'} and
                      fake_ws.wait_for(lambda: plg.logged('already open on 127.0.0.1'), 3))

        ps5.set_probe_open(False)
        plg.send('PortCheck', id='pc-closed', **base_cfg)
        reply_closed = json.loads(hub_sock.recv(1024).decode())
        fake_ws.check('PortCheck replies ok:true when probe_port closed',
                      reply_closed == {'id': 'pc-closed', 'ok': True})

        print('[*] 4b. Connect reply and FIFO queue during handshake')
        plg.send('Connect', id='conn-already', **base_cfg)
        reply_conn_already = json.loads(hub_sock.recv(1024).decode())
        fake_ws.check('Connect replies ok:true immediately when already connected',
                      reply_conn_already == {'id': 'conn-already', 'ok': True})

        disc_before_q = sum(1 for e in ps5.events if e[0] == 'TAK_DISCONNECT')
        plg.send('Disconnect', **base_cfg)
        fake_ws.wait_for(lambda: sum(1 for e in ps5.events if e[0] == 'TAK_DISCONNECT') > disc_before_q, 3)

        ps5.buttons_history.clear()
        ps5.button_seq_seen = None
        gohome_q_before = sum(1 for e in ps5.events if e[0] == 'CTRL' and e[1] == 0x14)
        plg.send('Connect', id='conn-fresh', **base_cfg)
        plg.send('GoHome', **base_cfg)
        plg.send('Up', **base_cfg)
        time.sleep(0.08)
        plg.send('Right', **base_cfg)
        time.sleep(0.08)
        plg.send('Cross', **base_cfg)
        reply_conn_fresh = json.loads(hub_sock.recv(1024).decode())
        fake_ws.check('Connect replies ok:true after async handshake completes',
                      reply_conn_fresh == {'id': 'conn-fresh', 'ok': True})
        fake_ws.check('FIFO queue delivers GoHome and all queued taps in order',
                      fake_ws.wait_for(
                          lambda: sum(1 for e in ps5.events if e[0] == 'CTRL' and e[1] == 0x14) == gohome_q_before + 1
                          and [b for b, down in ps5.buttons_history if down] == ['Up', 'Right', 'Cross'],
                          timeout=5))

        print('[*] 4c. A hold during the handshake keeps the queue and goes after it')
        disc_before_h = sum(1 for e in ps5.events if e[0] == 'TAK_DISCONNECT')
        plg.send('Disconnect', **base_cfg)
        fake_ws.wait_for(lambda: sum(1 for e in ps5.events if e[0] == 'TAK_DISCONNECT') > disc_before_h, 3)
        ps5.buttons_history.clear()
        ps5.button_seq_seen = None
        ps5.ctrl_delay_s = 0.4
        plg.send('Connect', id='conn-hold', **base_cfg)
        plg.send('Up', **base_cfg)
        time.sleep(0.05)
        plg.send('Left', **base_cfg)
        plg.send('Right', action='press', **base_cfg)
        reply_conn_hold = json.loads(hub_sock.recv(1024).decode())
        ps5.ctrl_delay_s = 0.0
        fake_ws.check('Connect replies ok:true with a hold pending',
                      reply_conn_hold == {'id': 'conn-hold', 'ok': True})
        for _ in range(4):
            time.sleep(0.15)
            plg.send('Right', action='repeat', **base_cfg)
        plg.send('Right', action='release', **base_cfg)
        fake_ws.check('queued taps survive a press during the handshake and the hold follows them',
                      fake_ws.wait_for(
                          lambda: [b for b, down in ps5.buttons_history if down] == ['Up', 'Left', 'Right']
                          and ('Right', False) in ps5.buttons_history,
                          timeout=5))

        print('[*] 5. Idle timeout disconnect & PowerOff goto_bed')
        fake_ws.check('Idle timeout disconnects Takion cleanly',
                      fake_ws.wait_for(lambda: ('TAK_DISCONNECT',) in ps5.events, 4))

        ps5.awake = True
        plg.send('PowerOff', **base_cfg)
        fake_ws.check('PowerOff sends goto_bed (0x50) and standby transitions',
                      fake_ws.wait_for(lambda: not ps5.awake and any(e[0] == 'CTRL' and e[1] == 0x50 for e in ps5.events), 4))

        print('[*] 6. Auto-pair via link_pin + account_id config fields')
        cred_file = os.path.join(plg.data, 'cred-127.0.0.1.json')
        if os.path.exists(cred_file):
            os.unlink(cred_file)
        ps5.awake = True
        ps5.ctrl_conn = None
        rgst_before = sum(1 for e in ps5.events if e[0] == 'RGST_OK')
        plg.send('Connect', **base_cfg, account_id='CAcGBQQDAgE=', link_pin='12345678')
        fake_ws.check('link_pin auto-pairs and connects DualSense(6)',
                      bool(fake_ws.wait_for(lambda: ps5.ctrl_conn == (1, 6), timeout=5)) and
                      sum(1 for e in ps5.events if e[0] == 'RGST_OK') == rgst_before + 1)
        disc_before = sum(1 for e in ps5.events if e[0] == 'TAK_DISCONNECT')
        plg.send('Disconnect', **base_cfg)
        fake_ws.wait_for(lambda: sum(1 for e in ps5.events if e[0] == 'TAK_DISCONNECT') > disc_before, 3)
        # Releasing a button while disconnected must not open a session
        ps5.ctrl_conn = None
        plg.send('Cross', action='release', **base_cfg)
        time.sleep(0.15)
        fake_ws.check('release while disconnected does not open session', ps5.ctrl_conn is None)
        # Subsequent command with wrong stale link_pin uses cached cred file instead of re-pairing
        ps5.ctrl_conn = None
        plg.send('Connect', **base_cfg, account_id='CAcGBQQDAgE=', link_pin='99999999')
        fake_ws.check('stale link_pin ignored once credentials cached',
                      bool(fake_ws.wait_for(lambda: ps5.ctrl_conn == (1, 6), timeout=5)))

        print('[*] 7. Pairing without UDP 9295 SRC3 responder (Onion HEN fallback)')
        try:
            ps5.udp_reg.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            ps5.udp_reg.close()
        except OSError:
            pass
        if os.path.exists(cred_file):
            os.unlink(cred_file)
        plg.clear_status()
        plg.send('pair', action='finish_pair', host='127.0.0.1', pin='CAcGBQQDAgE=:12345678')
        st = plg.status(timeout=5)
        fake_ws.check('pairing succeeds over TCP 9295 when UDP 9295 refuses SRC3',
                      st and st.get('ok') and st.get('stage') == 'done' and
                      st.get('config', {}).get('regist_key') == ps5.regist_key)

        print('[*] 8. SIGTERM stops the plugin')
        fake_ws.check('plugin exits cleanly on SIGTERM', plg.stop() == 0)

    finally:
        hub_sock.close()
        if plg.proc.poll() is None:
            plg.stop()
        ps5.stop()

    if fake_ws.failures:
        print(f'[-] Failures: {fake_ws.failures}')
        sys.exit(1)
    print('[+] Fake PS5 E2E tests passed')


if __name__ == '__main__':
    main()
