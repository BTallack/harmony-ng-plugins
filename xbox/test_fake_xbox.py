#!/usr/bin/env python3
"""xbox against fake consoles (discovery, connect handshake, encrypted session over UDP) and a fake
Hub (the device list on HUB_API_PORT and the datagram socket that takes answers and state reports).

The console's side of the cryptography is written here in plain Python, apart from the plugin's.
A real console was seen to do the same for discovery, connecting without an account, the join, the
console status, the acks and media keys (acknowledged, never a result).

The checks are in groups. Each is a process of its own with its plugin, consoles, Hub, ports and work
folder, and up to 6 run at once: they mostly wait.

Usage: test_fake_xbox.py <bin> <work> [group...]"""
import concurrent.futures, hashlib, hmac, http.server, json, os, secrets, socket, struct, subprocess, sys, threading, time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
# The groups, long ones first, and the plugin's times in them (test_net.h has the usual ones)
GROUPS = {'power': {'T_LOST_MS': '10000'}, 'handshake': {}, 'network': {'T_LOST_MS': '10000'}, 'storm': {'T_STABLE_MS': '60000'},
          'link': {}, 'state': {}, 'refused': {'T_RETRY_MS': '500'}, 'session': {}, 'keys': {}, 'restart': {}, 'devices': {},
          'names': {}, 'find': {}}


def folder(name):
    return os.path.join(WORK, str(list(GROUPS).index(name)))  # short: the path of a socket has at most 107 bytes


def run_group(name):
    t0 = time.time()
    r = subprocess.run([sys.executable, '-B', os.path.abspath(__file__), BIN, WORK, '--group', name], text=True,
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    print('[*] %s (%.0f s)\n%s' % (name, time.time() - t0, r.stdout), end='', flush=True)
    log_path = os.path.join(folder(name), 'plugin.log')
    if r.returncode and os.path.exists(log_path):
        with open(log_path, errors='replace') as log:
            print('--- plugin log of %s ---\n%s' % (name, log.read()), end='', flush=True)
    return name, r.returncode


if '--group' not in sys.argv:
    with concurrent.futures.ThreadPoolExecutor(6) as ex:
        bad = [name for name, rc in ex.map(run_group, sys.argv[3:] or GROUPS) if rc]
    print('[!] xbox: FAILED: ' + ', '.join(bad) if bad else '[+] xbox: all passed')
    sys.exit(1 if bad else 0)

GROUP = sys.argv[4]
PORT = 15050 + 10 * list(GROUPS).index(GROUP)
HUB_PORT, GW_PORT = PORT + 1, PORT + 2
WORK = folder(GROUP)
os.makedirs(WORK, exist_ok=True)

# ---- P-256 and AES-128-CBC ----

P = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
N = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
G = (0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296,
     0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5)


def ec_add(a, b):
    if a is None or b is None:
        return a or b
    if a[0] == b[0]:
        if (a[1] + b[1]) % P == 0:
            return None
        m = (3 * a[0] * a[0] - 3) * pow(2 * a[1], -1, P)
    else:
        m = (b[1] - a[1]) * pow(b[0] - a[0], -1, P)
    x = (m * m - a[0] - b[0]) % P
    return x, (m * (a[0] - x) - a[1]) % P


def ec_mul(k, pt):
    r = None
    while k:
        if k & 1:
            r = ec_add(r, pt)
        pt, k = ec_add(pt, pt), k >> 1
    return r


def xt(a):
    return (a << 1 ^ (0x1b if a & 0x80 else 0)) & 0xff


def gm(a, b):
    r = 0
    while b:
        if b & 1:
            r ^= a
        a, b = xt(a), b >> 1
    return r


def make_sbox():
    s = [0x63] * 256
    for a in range(1, 256):
        i = next(b for b in range(1, 256) if gm(a, b) == 1)
        v = 0
        for k in range(5):
            v ^= (i << k | i >> (8 - k)) & 0xff
        s[a] = v ^ 0x63
    return s


SBOX = make_sbox()
INV = [SBOX.index(i) for i in range(256)]
MUL = {k: [gm(a, k) for a in range(256)] for k in (2, 3, 9, 11, 13, 14)}


class Aes:
    def __init__(self, key):
        w, rc = [list(key[i:i + 4]) for i in range(0, 16, 4)], 1
        for i in range(4, 44):
            t = w[i - 1]
            if i % 4 == 0:
                t = [SBOX[t[1]] ^ rc, SBOX[t[2]], SBOX[t[3]], SBOX[t[0]]]
                rc = xt(rc)
            w.append([a ^ b for a, b in zip(w[i - 4], t)])
        self.rk = [sum(w[i:i + 4], []) for i in range(0, 44, 4)]

    def _mix(self, s, m):
        return [MUL[m[0]][s[c]] ^ MUL[m[1]][s[c - c % 4 + (c + 1) % 4]] ^
                (MUL[m[2]][s[c - c % 4 + (c + 2) % 4]] if m[2] != 1 else s[c - c % 4 + (c + 2) % 4]) ^
                (MUL[m[3]][s[c - c % 4 + (c + 3) % 4]] if m[3] != 1 else s[c - c % 4 + (c + 3) % 4]) for c in range(16)]

    def enc(self, b):
        s = [x ^ k for x, k in zip(b, self.rk[0])]
        for r in range(1, 11):
            s = [SBOX[s[(i + 4 * (i % 4)) % 16]] for i in range(16)]
            if r < 10:
                s = self._mix(s, (2, 3, 1, 1))
            s = [x ^ k for x, k in zip(s, self.rk[r])]
        return bytes(s)

    def dec(self, b):
        s = [x ^ k for x, k in zip(b, self.rk[10])]
        for r in range(9, -1, -1):
            s = [INV[s[(i - 4 * (i % 4)) % 16]] for i in range(16)]
            s = [x ^ k for x, k in zip(s, self.rk[r])]
            if r:
                s = self._mix(s, (14, 11, 13, 9))
        return bytes(s)

    def cbc(self, iv, d, enc=True):
        out = b''
        for i in range(0, len(d), 16):
            b = d[i:i + 16]
            if enc:
                iv = self.enc(bytes(x ^ y for x, y in zip(b, iv)))
                out += iv
            else:
                out += bytes(x ^ y for x, y in zip(self.dec(b), iv))
                iv = b
        return out


assert Aes(bytes(range(16))).enc(bytes.fromhex('00112233445566778899aabbccddeeff')).hex() == '69c4e0d86a7b0430d8cdb78070b4c55a'


def pad(d):
    return d + bytes([-len(d) % 16]) * (-len(d) % 16)


def sgs(s):
    s = s.encode()
    return struct.pack('>H', len(s)) + s + b'\0'


def make_cert(name, curve):
    pem, key = os.path.join(WORK, name + '.pem'), os.path.join(WORK, name + '.key')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:' + curve, '-nodes',
                    '-keyout', key, '-out', pem, '-days', '2', '-subj', '/CN=FD00000000000001'], check=True, capture_output=True)
    der = subprocess.run(['openssl', 'x509', '-in', pem, '-outform', 'DER'], check=True, capture_output=True).stdout
    sec1 = subprocess.run(['openssl', 'ec', '-in', key, '-outform', 'DER'], check=True, capture_output=True).stdout
    i = sec1.index(b'\x02\x01\x01\x04') + 5
    return der, int.from_bytes(sec1[i:i + 32], 'big')


# ---- The console ----

ACK, JOIN, STATUS, START, STARTED, DISCONNECT = 0x01, 0x03, 0x1e, 0x26, 0x27, 0x2a
MCMD, MRESULT = 0xf01, 0xf02
MEDIA = bytes.fromhex('48a9ca24eb6d4e128c43d57469edd3cd')


class Session:
    def __init__(self, box, addr, pub):
        z = ec_mul(box.sk, (int.from_bytes(pub[:32], 'big'), int.from_bytes(pub[32:], 'big')))[0].to_bytes(32, 'big')
        h = hashlib.sha512(bytes.fromhex('D637F1AAE2F0418C') + z + bytes.fromhex('A8F81A574E228AB7')).digest()
        self.ek, self.ik, self.hk = Aes(h[:16]), Aes(h[16:32]), h[32:]
        self.box, self.addr, self.pub, self.seq, self.chan = box, addr, pub, 0, {}
        self.join, self.media, self.acked, self.beats = None, [], [], 0
        self.closed = self.lost = False
        self.last = 0

    def mac(self, d):
        return d + hmac.new(self.hk, d, hashlib.sha256).digest()

    def packet(self, typ, p, flags=0, chan=0, to=None, seq=None, plen=None):
        if seq is None:
            self.seq += 1
            seq = self.seq
        h = struct.pack('>HHIIIHQ', 0xD00D, len(p) if plen is None else plen, seq, self.pid if to is None else to, 0,
                        0x8000 | flags | typ, chan)
        return self.mac(h + self.ek.cbc(self.ik.cbc(bytes(16), h[:16]), pad(p)))

    def send(self, *a, **k):
        self.box.out(self.packet(*a, **k), self.addr)

    def status(self, **k):
        b = self.box
        p = struct.pack('>IIII', 0, 10, 0, 26100) + sgs('en-US') + struct.pack('>H', len(b.titles))
        for tid, disp, aum in b.titles:
            p += struct.pack('>IH', tid, disp) + bytes(32) + sgs(aum)
        self.send(STATUS, p, flags=0x2000, **k)

    def open(self, d):
        """A message of the plugin: checked as a console has to"""
        if len(d) < 58 or self.mac(d[:-32]) != d:
            self.box.errors.append('bad HMAC')
            return
        _, n, seq, to, frm, f, chan = struct.unpack('>HHIIIHQ', d[:26])
        body = self.ek.cbc(self.ik.cbc(bytes(16), d[:16]), d[26:-32], False)
        if to != 0 or frm != self.pid or f & 0xC000 != 0x8000 or len(body) != len(pad(body[:n])) or body != pad(body[:n]):
            self.box.errors.append('bad header or padding')
        if seq <= self.last and f & 0xfff != JOIN:
            self.box.errors.append('sequence number %d after %d' % (seq, self.last))
        self.last = max(self.last, seq)
        return f & 0xfff, f, seq, chan, body[:n]


class Xbox:
    def __init__(self, ip, name, uuid, curve='prime256v1'):
        self.ip, self.name, self.uuid, self.on, self.flags = ip, name, uuid, False, 6
        self.cert, self.sk = make_cert(name, curve)
        self.titles = [(0x2cb9057f, 0x8000, 'Xbox.Dashboard_8wekyb3d8bbwe!Xbox.Dashboard.Application')]
        self.result, self.chan_result = 0, 0
        self.media_result = None  # a real console only acknowledges a media key
        self.ack_media = True
        self.lose = 0             # that many discovery requests get no answer
        self.reply = None         # discovery: this function makes the answer
        self.connect_reply = None # connect: the same
        self.lose_join = 0        # that many joins get lost
        self.after_join = None    # called with the session once it is open
        self.asks, self.connects, self.sessions, self.errors = [], 0, [], []
        self.pid = 30
        self.lock = threading.RLock()
        self.open()

    def open(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind((self.ip, PORT))
        threading.Thread(target=self.run, args=(self.sock,), daemon=True).start()

    def close(self):
        s = self.sock
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        s.close()

    def out(self, d, addr):
        try:
            self.sock.sendto(d, addr)
        except OSError:
            pass

    @property
    def s(self):
        return self.sessions[-1] if self.sessions else None

    def discovery(self):
        u = struct.pack('>IH', self.flags, 1) + sgs(self.name) + sgs(self.uuid) + struct.pack('>IH', 0, len(self.cert)) + self.cert
        return struct.pack('>HHH', 0xDD01, len(u), 2) + u

    def off(self):
        self.on = False
        self.sessions.append(None)
        return time.time()

    def run(self, sock):
        while True:
            try:
                d, addr = sock.recvfrom(4096)
            except OSError:
                return
            if not d:
                return
            with self.lock:
                self.packet(d, addr)

    def packet(self, d, addr):
        if d == bytes.fromhex('dd00000a000000000000000400000002'):
            self.asks.append(time.time())
            if self.lose:
                self.lose -= 1
            elif self.on:
                self.out(self.reply(self.discovery()) if self.reply else self.discovery(), addr)
            return
        if not self.on:
            return
        t = struct.unpack('>H', d[:2])[0]
        if t == 0xCC00:
            self.connect(d, addr)
        elif t == 0xD00D and self.s and self.s.addr == addr:
            m = self.s.open(d)
            if m:
                self.message(self.s, *m)
        else:
            self.errors.append('unexpected packet %04x' % t)

    def connect(self, d, addr):
        self.connects += 1
        _, ul, pl, v = struct.unpack('>HHHH', d[:8])
        s = Session(self, addr, d[26:90])
        if ul != 98 or v != 2 or d[24:26] != b'\0\0' or s.mac(d[:-32]) != d:
            self.errors.append('bad connect request')
            return
        p = s.ek.cbc(d[90:106], d[106:-32], False)
        n = struct.unpack('>I', p[6:10])[0]
        if pl != 18 or p != pad(sgs('') * 2 + struct.pack('>III', n, n, n + 1)):
            self.errors.append('bad connect payload')
        self.pid += 1
        s.pid = self.pid
        iv = secrets.token_bytes(16)
        r = s.mac(struct.pack('>HHHH', 0xCC01, 16, 8, 2) + iv + s.ek.cbc(iv, pad(struct.pack('>HHI', self.result, 0, s.pid))))
        if self.connect_reply:
            r = self.connect_reply(r)
        if self.result == 0:
            self.sessions.append(s)
        self.out(r, addr)

    def message(self, s, typ, flags, seq, chan, p):
        if s.lost:
            return
        if flags & 0x2000 and not (typ == JOIN and self.lose_join) and not (typ == MCMD and not self.ack_media):
            s.send(ACK, struct.pack('>IIII', seq, 1, seq, 0), chan=1 << 60)
        if typ == JOIN and self.lose_join:
            self.lose_join -= 1
            s.send(ACK, struct.pack('>III', 0, 0, 0), flags=0x2000, chan=1 << 60)  # only a sign of life
            return
        if typ == JOIN:
            s.join = p
            if flags & 0x2000 == 0 or seq != 1:
                self.errors.append('join without ack request')
            s.status()
            if self.after_join:
                self.after_join(s)
        elif typ == ACK:
            n = struct.unpack('>I', p[4:8])[0]
            s.acked.extend(struct.unpack('>%dI' % n, p[8:8 + 4 * n]))
            s.beats += n == 0
        elif typ == START:
            req, title = struct.unpack('>II', p[:8])
            s.chan[p[8:24]] = 0x90 + req
            s.send(STARTED, struct.pack('>IQI', req, 0x90 + req, self.chan_result))
        elif typ == MCMD:
            req, title, code = struct.unpack('>QII', p)
            if chan != s.chan.get(MEDIA) or not flags & 0x2000:
                self.errors.append('media command on channel %x' % chan)
            s.media.append((title, code))
            if self.media_result is not None:
                s.send(MRESULT, struct.pack('>QI', req, self.media_result), flags=0x2000, chan=chan)
        elif typ == DISCONNECT:
            if p != bytes(8):
                self.errors.append('bad disconnect')
            s.closed = True
        else:
            self.errors.append('unexpected message %x' % typ)

    def up(self):
        """The session is open, the media channel too, and the status was acknowledged"""
        s = self.s
        return s and s.join and len(s.chan) == 1 and 2 in s.acked and s


def status_msg(tid, aum):
    return struct.pack('>IIII', 0, 10, 0, 26100) + sgs('en-US') + struct.pack('>HIH', 1, tid, 0x8000) + bytes(32) + sgs(aum)


# ---- The gateway: answers echo requests ----

class Gateway:
    def __init__(self):
        self.on, self.asks = True, 0
        self.after = None  # called once, after an answer
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(('127.0.0.1', GW_PORT))
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            d, addr = self.sock.recvfrom(4096)
            self.asks += 1
            if self.on and d[:2] == b'\x08\0':
                self.sock.sendto(b'\0' + d[1:], addr)
                if self.after:
                    self.after = self.after()


# ---- The Hub ----

def dev(did, host, **kw):
    return dict({'id': did, 'name': 'Xbox', 'type': 'Combined', 'transports': ['ir', 'plugin'], 'plugin': 'xbox',
                 'stateSource': 'plugin', 'config': {'host': host}, 'commands': [{'name': 'A', 'x': '"host":"1.2.3.4"'}]}, **kw)


DEVICES = [dev('4', '127.0.0.1'), dev('8', '127.0.0.2', stateSource='assumed'), {'id': '1', 'name': 'TV', 'commands': []}]


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = json.dumps({'devices': DEVICES}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


hub = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), HubApi)
threading.Thread(target=hub.serve_forever, daemon=True).start()
hub_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_path):
    os.unlink(hub_path)
hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_sock.bind(hub_path)
reports, replies = [], {}


def read_hub():
    while True:
        m = json.loads(hub_sock.recv(65536))
        if 'reporter' in m:
            reports.append((time.time(), m))
        else:
            replies[m['id']] = (time.time(), m)


threading.Thread(target=read_hub, daemon=True).start()


def state(did='4'):
    return next((s for s in reports[-1][1]['states'] if s['device'] == did), None) if reports else None


def wait_state(timeout=4, **want):
    """When a report said all of want: its time"""
    n = [len(reports) - 1 if reports else 0]

    def seen():
        for t, r in reports[n[0]:]:
            for s in r['states']:
                if s['device'] == '4' and all(s.get(k) == v for k, v in want.items()):
                    return t
    return wait_for(seen, timeout)


gw = Gateway()
one = Xbox('127.0.0.1', 'Living Room', 'id-1')
two = Xbox('127.0.0.2', 'Bed\x07room', 'id-2')
NO_NET, NAME = os.path.join(WORK, 'no_net'), os.path.join(WORK, 'name')
STORE = os.path.join(WORK, 'data', 'consoles')
for f in (NO_NET, NAME, STORE):
    if os.path.exists(f):
        os.unlink(f)
count = [0]
EVERY_REPORT = []  # with those of the plugin's earlier runs


def start():
    """The plugin, again after a stop: then nothing was reported yet"""
    global p
    EVERY_REPORT.extend(reports)
    reports.clear()
    p = Plugin(BIN, WORK, 'xbox', dict({'HARMONY_HUB_SOCKET': hub_path, 'T_NO_NET': NO_NET, 'T_NAME': NAME, 'T_XBOX_PORT': str(PORT),
                                        'T_HUB_PORT': str(HUB_PORT), 'T_GW_PORT': str(GW_PORT)}, **GROUPS[GROUP]))


def send(cmd, action='tap', host='127.0.0.1', **kw):
    count[0] += 1
    rid = 'r%d' % count[0]
    p.send(cmd, action, id=rid, device_id='4', config={'host': host} if host else {}, **kw)
    return rid


def reply(rid, timeout=4):
    r = wait_for(lambda: replies.get(rid), timeout)
    return r[1] if r else {'ok': None, 'reason': 'NO ANSWER'}


def media(s, since=0):
    return [code for _, code in s.media[since:]]


def up():
    """The console on, its session open, the state at the Hub"""
    one.on = True
    s = wait_for(one.up)
    check('on, session open', s and wait_state(power='on', app='Home'))
    return s


def powers(since=0):
    return [s['power'] for _, r in reports[since:] for s in r['states'] if s['device'] == '4']


def g_state():
    # unknown until the console has answered once
    check('first report: unknown', wait_state(available=False, power='unknown'))
    time.sleep(2.2)
    check('a silent address stays unknown, never off', set(powers()) == {'unknown'})
    check('asked with and without misses: at 1 s, again after 0.2 s, 1 s once silent',
          abs(one.asks[1] - one.asks[0] - 0.2) < 0.1 and one.asks[-1] - one.asks[-2] > 0.8)
    check('key: no answer from the Xbox', 'does not answer' in reply(send('Play')).get('reason', ''))
    check('a device whose state is not from the plugin is not watched', not two.asks)
    # on
    one.on = True
    t = time.time()
    t1 = wait_state(power='on', available=True)
    check('on within 1.5 s (%.2f s)' % ((t1 or 0) - t), t1 and t1 - t < 1.5)
    s = wait_for(one.up)
    check('session open, media channel, status acknowledged', s)
    check('join: a PC app, 1080 x 1920, named Harmony-NG',
          s and s.join == struct.pack('>HHHHHQIII', 4, 1080, 1920, 96, 96, 2**64 - 1, 15, 6, 2) + sgs('Harmony-NG'))
    check('app Home, nothing said of playing', wait_state(power='on', app='Home', playing=None, volume=None, input=None))
    one.titles = [(7, 1, 'Snapped_x!App'), (0x3d705025, 0x8000, '4DF9E0F8.Netflix_mcm4njqhnhss8!App')]
    s.status()
    check('app in focus: Netflix', wait_state(app='Netflix'))
    one.titles = [(9, 0x8000, 'A' * 60 + '_x!App')]
    s.status()
    check('a long name is cut to the 32 bytes the Hub takes', wait_state(app='A' * 32))
    one.titles = [(0x2cb9057f, 0x8000, 'Xbox.Dashboard_8wekyb3d8bbwe!App')]
    s.status()
    wait_state(app='Home')
    # media keys go to the app in focus
    one.titles = [(0x77, 0x8000, 'SpotifyAB.SpotifyMusic_x!App')]
    s.status()
    wait_state(app='SpotifyAB.SpotifyMusic')
    for name, code in (('Pause', 4), ('Play', 2), ('PlayPause', 8), ('Stop', 0x10), ('Next', 0x40), ('Previous', 0x80), ('FastForward', 0x100),
                       ('Rewind', 0x200)):
        check(name, reply(send(name))['ok'] and s.media[-1] == (0x77, code))
    n = len(s.media)
    check('a held media key acts once', reply(send('Next', 'press'))['ok'] and reply(send('Next', 'repeat'))['ok'] and
          reply(send('Next', 'release'))['ok'] and len(s.media) == n + 1)
    one.media_result = 0
    check('a console that sends a result too', reply(send('Play'))['ok'])
    one.media_result = 0x80004005
    reply(send('Play'))
    check('a result that refuses it is logged', wait_for(lambda: p.logged('refused the media key (0x80004005)'), 2))
    one.ack_media = False
    r = reply(send('Play'))
    check('refused without an ack: said so', r['ok'] is False and '80004005' in r['reason'])
    one.media_result = None
    t = time.time()
    r = reply(send('Play'))
    check('no answer from the console: said within 2 s (%.2f s)' % (time.time() - t), r['ok'] is False and time.time() - t < 2)
    one.ack_media = True


def g_keys():
    s = up()
    ids = [send('Next') for _ in range(8)]
    rs = [reply(i) for i in ids]
    got = sum(r['ok'] is True for r in rs)
    check('8 at once: %d taken, the others refused' % got, got >= 4 and all(r['ok'] or 'too many' in r['reason'] for r in rs) and
          media(s) == [0x40] * got)
    for cmd, text in (('PowerOff', 'infrared'), ('PowerOn', 'infrared'), ('VolumeUp', 'unknown command'), ('A', 'unknown command')):
        r = reply(send(cmd))
        check('%s refused' % cmd, r['ok'] is False and text in r['reason'])
    check('no address set', 'IP address' in reply(send('Play', host='')).get('reason', ''))
    # malformed packets change nothing
    mc = s.chan[MEDIA]
    good = one.discovery()
    before = dict(state())
    evil = status_msg(5, 'Evil_x!App')

    def bad(typ, body, **kw):
        s.seq += 1  # as a console numbers them: an old number alone would be refused
        return s.packet(typ, body, seq=s.seq, **kw)
    pk = bad(STATUS, evil, flags=0x2000)
    pks = [b'\xd0', b'\xd0\x0d', pk[:20], pk[:26], pk[:58], pk[:-1], pk + b'\0', pk[:-1] + bytes([pk[-1] ^ 1]),
           pk[:30] + bytes([pk[30] ^ 1]) + pk[31:], os.urandom(200), b'\xd0\x0d' + os.urandom(1400),
           bad(STATUS, evil, flags=0x1000),            # a part of a longer message
           bad(0xf03, os.urandom(90), chan=mc), bad(0xf00, bytes(4), chan=mc),  # media states are not used
           bad(STATUS, evil, to=s.pid + 1),            # for another client
           bad(STATUS, evil, plen=len(evil) + 64),     # a length that does not fit, HMAC right
           bad(STATUS, evil, plen=0), bad(STATUS, evil, plen=0xffff),
           bad(STATUS, evil[:40]), bad(STATUS, evil[:-3]),  # cut inside, HMAC right
           bad(STATUS, evil[:23] + b'\xff\xff' + evil[25:60]),
           bad(STARTED, b'\0' * 3), bad(STARTED, struct.pack('>IQI', 77, 1, 0)),
           bad(MRESULT, b'\1', chan=mc), bad(ACK, struct.pack('>II', 1, 0xffffffff)),
           bad(ACK, b''), bad(0x7ff, os.urandom(50)), good[:5], good[:20], b'\xdd\x01' + b'\xff' * 60,
           b'\xcc\x01' + os.urandom(80), b'\xcc\x01']
    for b in pks:
        one.out(b, s.addr)
    time.sleep(1.5)
    check('%d malformed packets: the state is the same, the session too' % len(pks), dict(state()) == before and one.s is s and not s.closed)
    k = len(s.media)
    check('and keys still work', reply(send('Stop'))['ok'] and media(s, k) == [0x10] and p.proc.poll() is None)
    # stop
    t = time.time()
    rc = p.stop()
    check('stop: ends at once, the session closed', rc == 0 and time.time() - t < 0.5 and
          wait_for(lambda: s.closed) and not os.path.exists(p.sock))
    n = len(reports)
    time.sleep(0.3)
    check('no last report', len(reports) == n)


def g_power():
    """Lost packets, off, on. The session is lost only after 10 s here, as in the real plugin: an off has to end it itself."""
    s = up()
    time.sleep(1.2)
    for n in (1, 3):
        k = len(one.asks)
        one.lose = n
        wait_for(lambda: len(one.asks) > k + n, 4)
        a = one.asks[k:k + n + 1]
        check('%d lost: asked again after 0.2 s' % n, all(0.15 < y - x < 0.45 for x, y in zip(a, a[1:])))
        time.sleep(1.2)
        check('%d lost: still on, same session' % n, state()['power'] == 'on' and one.s is s)
    times = []
    for i in range(3):
        wait_state(power='on')
        wait_for(one.up)
        time.sleep(1.2 + 0.35 * i)  # another moment of the 1 s each time, and no report just before
        t = one.off()
        t1 = wait_state(power='off', available=True, app=None)
        times.append((t1 or 99) - t)
        if i == 0:
            t = time.time()
            r = reply(send('Play'))
            check('a key to an Xbox that is off is refused at once', r['ok'] is False and 'off' in r['reason'] and time.time() - t < 0.5)
        time.sleep(1.1)
        t = time.time()
        one.on = True
        t1 = wait_state(power='on')
        times.append((t1 or 99) - t)
    print('    off after %s s, on after %s s' % (', '.join('%.2f' % x for x in times[::2]), ', '.join('%.2f' % x for x in times[1::2])))
    check('off 0.6 to 2.2 s after the console went silent, its app gone', all(0.6 < x < 2.2 for x in times[::2]))
    check('on at most 1.4 s after it answers', all(x < 1.4 for x in times[1::2]))
    check('a new session after each on', wait_for(one.up) and wait_state(app='Home'))
    time.sleep(1.2)
    one.close()
    check('the port closed (the network says "unreachable"): off', wait_state(power='off'))
    one.open()
    check('on', wait_state(power='on'))


def g_network():
    """The Hub's own network is silent: the gateway too, not only the console"""
    def silent(yes):
        one.on, gw.on = not yes, not yes
    s = up()
    check('the gateway is asked once it is of use', wait_for(lambda: gw.asks))
    time.sleep(1.2)
    n = len(reports)
    for sec in (0.8, 1.0, 1.3):
        silent(True)
        time.sleep(sec)
        silent(False)
        time.sleep(1.1)
    check('silent for 0.8, 1.0 and 1.3 s: on all along, the session too', set(powers(n)) <= {'on'} and one.s is s and one.connects == 1)
    k = gw.asks
    silent(True)
    wait_for(lambda: gw.asks == k + 4)
    gw.after = lambda: setattr(one, 'on', True)
    gw.on = True
    time.sleep(1.5)
    check('the gateway is back 0.2 s before the console: still on', one.on and set(powers(n)) <= {'on'} and one.s is s)
    n = len(reports)
    silent(True)
    t = time.time()
    t1 = wait_state(power='unknown', available=False)
    check('silent for longer: unknown (%.2f s), not off' % ((t1 or 99) - t), t1 and t1 - t < 3 and 'off' not in powers(n))
    time.sleep(1.5)
    check('and stays so', powers(n)[-1] == 'unknown' and 'off' not in powers(n))
    silent(False)
    check('the network is back, the console too: on', wait_state(power='on') and 'off' not in powers(n))
    wait_for(one.up)
    silent(True)
    wait_state(power='unknown')
    gw.on = True
    check('the network is back, the console is not: off', wait_state(power='off'))


def g_link():
    """The Hub's link is down; a report the Hub did not take; nothing changes for a while"""
    up()
    k = gw.asks
    time.sleep(6)
    check('the gateway is asked once while the console answers', k <= 1 and gw.asks == 1)
    quiet = [t for t, _ in reports[-2:]]
    check('nothing changes: a report every 5 s (%.2f s)' % (quiet[1] - quiet[0]), 4.9 < quiet[1] - quiet[0] < 6)
    open(NO_NET, 'w').close()
    check('no link: unknown, not off', wait_state(power='unknown', available=False))
    time.sleep(1.5)
    check('and stays so', state()['power'] == 'unknown')
    os.unlink(NO_NET)
    check('on again', wait_state(power='on') and wait_for(one.up))
    # the Hub's socket is away when the off is reported
    time.sleep(1.2)
    os.rename(hub_path, hub_path + '.x')
    one.off()
    time.sleep(2.5)
    os.rename(hub_path + '.x', hub_path)
    t = time.time()
    t1 = wait_state(power='off')
    check('a report the Hub did not take is sent again soon (%.2f s)' % ((t1 or 99) - t), t1 and t1 - t < 1.4)


def g_restart():
    """The console's address is kept: silent after a restart, it is off"""
    gw.on = False
    up()
    time.sleep(1.2)
    with open(STORE) as f:
        check('the address is stored', f.read() == '127.0.0.1\n')
    one.off()
    t = time.time()
    t1 = wait_state(power='off', timeout=6)
    check('a gateway that never answered is no witness: off all the same (%.2f s)' % ((t1 or 99) - t), t1 and t1 - t < 2.2 and
          'unknown' not in powers(2))
    p.stop()
    start()
    time.sleep(2.5)
    check('started again without a network: unknown', set(powers()) == {'unknown'})
    gw.on = True
    check('with one: off, though it never answered this time', wait_state(power='off', available=True))
    one.on = True
    check('on', wait_state(power='on'))
    one.uuid = 'id-9'
    check('another console at the address: the log says so', wait_for(lambda: p.logged('another Xbox has this address')))
    with open(STORE) as f:
        check('stored once', f.read() == '127.0.0.1\n')


def g_session():
    s = up()
    check('signs of life', wait_for(lambda: s.beats >= 3))
    # an older message after a newer one
    old, new = s.packet(STATUS, status_msg(1, 'Old.Game_x!App'), flags=0x2000), s.packet(STATUS, status_msg(2, 'New.Game_x!App'), flags=0x2000)
    n = s.seq - 1
    one.out(old, s.addr)
    wait_state(app='Old.Game')
    one.out(new, s.addr)
    check('a newer status', wait_state(app='New.Game'))
    bye = s.packet(DISCONNECT, bytes(8))
    three = s.packet(STATUS, status_msg(4, 'Third.Game_x!App'), flags=0x2000)
    one.out(three, s.addr)
    wait_state(app='Third.Game')
    k = len(reports)
    for x in (new, old, bye):
        one.out(x, s.addr)
    check('the older ones again are acknowledged', wait_for(lambda: s.acked.count(n) == 2 and s.acked.count(n + 1) == 2))
    time.sleep(1.3)
    s.send(STATUS, status_msg(3, 'Last.Game_x!App'), flags=0x2000)
    check('but not used, the session goes on', wait_state(app='Last.Game') and one.s is s and
          {x['app'] for _, r in reports[k:] for x in r['states'] if x['device'] == '4'} <= {'Third.Game', 'Last.Game'})
    # sessions that end
    s.lost = True
    t = time.time()
    check('a session the console forgot: a new one', wait_for(lambda: one.s is not s and one.up(), 5))
    print('    after %.1f s' % (time.time() - t))
    check('on all along', set(powers(1)) == {'on'})
    s = one.s
    time.sleep(0.2)
    one.lose_join = 2
    s.send(DISCONNECT, bytes(8))
    check('closed by the console: a new one, though two joins get lost', wait_for(lambda: one.s is not s and one.up(), 5))
    s = one.s
    time.sleep(0.2)
    s.lost = True
    wait_for(lambda: one.s is not s, 5)
    check('a key right after goes to the new one', reply(send('Play'))['ok'] and media(one.s) == [2])
    s = wait_for(one.up)
    one.ack_media = False
    rid = send('Next')
    wait_for(lambda: s.media)
    s.send(DISCONNECT, bytes(8))
    r = reply(rid)
    check('a media key whose ack is lost with the session: said so', r['ok'] is False and 'session ended' in r['reason'])
    check('and not sent again in the next one', wait_for(lambda: one.s is not s and one.up(), 5) and not time.sleep(0.3) and not one.s.media)


def g_storm():
    """A console that ends every session soon: tried less and less often"""
    one.after_join = lambda s: s.send(DISCONNECT, bytes(8))
    one.on = True
    wait_state(power='on')
    time.sleep(7)
    check('closed after each join: %d sessions in 7 s' % one.connects, 2 <= one.connects <= 4)
    check('a key: why there is no session', 'closes the session' in reply(send('Play')).get('reason', ''))
    one.off()
    wait_state(power='off')
    one.after_join = lambda s: setattr(s, 'lost', True)
    k = one.connects
    one.on = True
    wait_state(power='on')
    time.sleep(7)
    check('silent after each join: %d sessions in 7 s' % (one.connects - k), 2 <= one.connects - k <= 3)
    check('on all the same', state()['power'] == 'on')


def g_refused():
    """A console that takes no connection without an account"""
    one.result, one.flags = 3, 2
    one.on = True
    check('on all the same', wait_state(power='on', app=None))
    check('the log says why', wait_for(lambda: p.logged('does not allow connections without an account')))
    r = reply(send('Play'))
    check('so does the answer to a key', r['ok'] is False and 'without an account' in r['reason'])
    k = one.connects
    time.sleep(5)
    check('tried again, less and less often (%d in 5 s)' % (one.connects - k), 1 <= one.connects - k <= 3)
    one.off()
    check('off works', wait_state(power='off'))
    one.on = True
    wait_state(power='on')
    one.result, one.flags = 0, 6
    check('allowed again: session open without a restart', wait_for(one.up, 12))
    one.off()
    wait_state(power='off')
    one.chan_result = 0x8007
    one.on = True
    wait_for(lambda: one.s and len(one.s.chan) == 1)
    r = reply(send('Play'))
    check('no media channel: the key says so, the app is still known', r['ok'] is False and 'does not take' in r['reason'] and
          wait_state(app='Home'))


def g_handshake():
    for name, attr, f in (('certificate cut off', 'reply', lambda d: d[:2] + struct.pack('>H', 60) + d[4:66]),
                          ('certificate damaged', 'reply', lambda d: d[:-200] + bytes(200)),
                          ('connect answer with a wrong HMAC', 'connect_reply', lambda d: d[:-1] + bytes([d[-1] ^ 1])),
                          ('connect answer cut', 'connect_reply', lambda d: d[:40]),
                          ('connect answer with a wrong length', 'connect_reply', lambda d: d[:4] + b'\x40\x00' + d[6:])):
        setattr(one, attr, f)
        one.on = True
        ok = wait_state(power='on')
        k = len(one.sessions)
        time.sleep(0.8)
        check(name + ': on, no session', ok and state()['power'] == 'on' and state()['app'] is None and
              not any(x and x.join for x in one.sessions[max(k - 1, 0):]))
        setattr(one, attr, None)
        one.off()
        wait_state(power='off')
    one.on = True
    check('good ones', wait_state(power='on') and wait_for(one.up, 12))
    one.reply = lambda d: d[:9]
    check('only broken discovery answers: that is no answer', wait_state(power='off'))


def g_devices():
    s = up()
    rid = send('Play', host='127.0.0.2')
    two.on = True
    check('a key to a console that is not watched opens a session', reply(rid)['ok'] and media(two.s) == [2])
    check('and it is closed when no key came for a while', wait_for(lambda: two.s.closed, 6))
    k = len(two.asks)
    time.sleep(1.5)
    check('then it is left alone', len(two.asks) == k)
    DEVICES[0] = dev('4', '127.0.0.2')
    check('another address: the old session is closed, the new one opened',
          wait_for(lambda: s.closed and not two.s.closed and two.up(), 6) and wait_state(power='on'))
    DEVICES[0] = dev('4', '127.0.0.1')
    check('and back', wait_for(lambda: two.s.closed and not one.s.closed and one.up(), 6) and wait_state(power='on', app='Home'))


def g_names():
    """A host name that gets another address: nothing is known of that one"""
    one.on = True
    check('by name: on', wait_state(power='on', app='Home'))
    one.off()
    check('off', wait_state(power='off'))
    with open(NAME, 'w') as f:
        f.write('127.0.0.2')
    check('its name has another, silent address: unknown', wait_state(power='unknown', available=False))
    time.sleep(1.5)
    check('and stays so', state()['power'] == 'unknown')
    two.on = True
    check('that one answers: on', wait_state(power='on'))


def g_find():
    two.flags = 2
    one.on = two.on = True
    p.send('pair', 'start_pair', timeout_s=6)
    st = p.status()
    check('both found, with their names', st and st['ok'] and st['stage'] == 'done' and 'Living Room at 127.0.0.1' in st['message'] and
          'Bedroom at 127.0.0.2 (allows no connections' in st['message'])
    check('the address is filled in', st and st['config']['host'] in ('127.0.0.1', '127.0.0.2'))
    more = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(9)]
    for i, x in enumerate(more):
        x.bind(('127.0.0.%d' % (20 + i), 0))
    packet = Xbox.packet

    def crowd(self, d, addr):
        packet(self, d, addr)
        if d[:2] == b'\xdd\x00' and self.s and addr != self.s.addr:
            for x in more:
                x.sendto(self.discovery(), addr)

    def cpu():
        with open('/proc/%d/stat' % p.proc.pid) as f:
            a = f.read().split()
        return (int(a[13]) + int(a[14])) / os.sysconf('SC_CLK_TCK')
    wait_for(one.up)
    Xbox.packet = crowd
    p.clear_status()
    t = cpu()
    p.send('pair', 'start_pair', timeout_s=6)
    st = p.status()
    t = cpu() - t
    check('more than 8 answers: 8 listed, without a busy loop (%.2f s of CPU)' % t, st and st['ok'] and t < 0.4)
    Xbox.packet = packet
    one.off()
    two.on = False
    p.clear_status()
    p.send('pair', 'start_pair', timeout_s=6)
    st = p.status()
    check('none: turn it on first', st and st['ok'] is False and st['stage'] == 'error' and 'Turn the Xbox on' in st['message'])


if GROUP == 'names':
    DEVICES[0] = dev('4', 'xbox.lan')
    with open(NAME, 'w') as f:
        f.write('127.0.0.1')
p = None
start()
if GROUP == 'find':
    p.clear_status()
globals()['g_' + GROUP]()
if p.proc.poll() is None:
    check('ends well', p.stop() == 0)

runs = {}
for t, r in EVERY_REPORT + reports:
    runs.setdefault(r['session'], []).append((t, r['seq']))
gaps = [b[0] - a[0] for x in runs.values() for a, b in zip(x, x[1:])]
check('never two reports within 1 s (%.2f s)' % min(gaps), min(gaps) > 1.0)
check('a report at least every 5 s, a little later when an answer is missing (%.2f s)' % max(gaps), max(gaps) < 7)
check('sequence numbers go up', all(a[1] < b[1] for x in runs.values() for a, b in zip(x, x[1:])))
pubs = [s.pub for box in (one, two) for s in box.sessions if s and s.join]
check('%d sessions, each with its own key' % len(pubs), len(set(pubs)) == len(pubs))
check('nothing wrong in what the consoles got: %s' % (one.errors + two.errors), not one.errors + two.errors)
if failures:
    print('[!] %d FAILED: %s' % (len(failures), '; '.join(failures)))
    sys.exit(1)
