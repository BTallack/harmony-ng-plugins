#!/usr/bin/env python3
"""End-to-end check of the android-tv plugin against a fake TV (TLS on 127.0.0.1:6466).

Build the plugin for the host with a scratch data dir, then run:
  gcc -DATV_DATA_DIR='"<dir>"' -I<bearssl>/inc -I<repo>/common android_tv.c <host libbearssl.a> -o <bin>
  python3 test_fake_tv.py <bin> <dir>
The device state (reports to a fake Hub) has its own run, on a build with short times (see
scripts/run_host_tests.sh): python3 test_fake_tv.py <bin> <dir> state
Needs openssl on PATH (makes the fake TV's certificate).
"""
import http.server, os, re, socket, ssl, struct, subprocess, sys, threading, time, json, queue

BIN, WORK = sys.argv[1], sys.argv[2]
os.makedirs(WORK, exist_ok=True)
SOCK = os.path.join(WORK, 'atv.sock')
CERT, KEY = os.path.join(WORK, 'tv.pem'), os.path.join(WORK, 'tv.key')
if not os.path.exists(CERT):
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', KEY, '-out', CERT,
                    '-days', '2', '-subj', '/CN=faketv'], check=True, capture_output=True)


def varint(n):
    out = b''
    while n >= 0x80:
        out += bytes([(n & 0x7F) | 0x80]); n >>= 7
    return out + bytes([n])


def framed(payload):
    return varint(len(payload)) + payload


def read_varint(f):
    n = shift = 0
    while True:
        b = f.read(1)
        if not b:
            raise EOFError
        n |= (b[0] & 0x7F) << shift
        if not b[0] & 0x80:
            return n
        shift += 7


CONFIGURE = framed(b'\x0a\x03\x08\xee\x04')
SET_ACTIVE = framed(b'\x12\x03\x08\xee\x04')
PING = framed(b'\x42\x02\x08\x07')
ERROR = framed(b'\x1a\x02\x08\x01')
VOLUME = framed(b'\xa2\x02' + bytes([60]) + b'\x0a' + bytes([58]) + b'x' * 58)  # unrelated message, 62+ bytes
# RemoteStart (field 40): started = 1 is on. A false one is left out, so standby is an empty message
ON, STANDBY = framed(b'\xc2\x02\x02\x08\x01'), framed(b'\xc2\x02\x00')
BIG = framed(b'\xa2\x02\x83\x10' + b'y' * 2051)                             # larger than the plugin buffer


class FakeTV:
    """Accepts sessions, answers the handshake, records every message the plugin sends."""

    def __init__(self, addr='127.0.0.1', rcvbuf=0):
        self.addr = addr
        self.rcvbuf = rcvbuf            # small receive buffer: a TV that stops reading fills it soon
        self.msgs = queue.Queue()       # (session number, top field, payload)
        self.sessions = 0
        self.ended = 0                  # number of the last session the plugin closed
        self.conn, self.conn_n = None, 0   # the last session that is ready, and its number
        self.silent = False             # stop pinging
        self.error_on_key = None        # keycode that makes the TV answer with RemoteError
        self.refusing = False           # TV off the network: connections refused
        self.ping_in_handshake = False  # a ping in the same TLS record as the TV's set_active
        self.power = None               # sent on each new session: True on, False standby, None nothing
        self.close_after = 0.2          # with tls_close: so long after the handshake
        self.tls_close = False          # end each session with a TLS close_notify after the handshake
        self.stall = False              # stop reading the session (its receive window fills)
        self.reset = False              # with stall: then end it with a TCP reset
        self.ping_then_reset = False    # after the next key: a ping, then a TCP reset at once
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(CERT, KEY)
        self.srv = None
        threading.Thread(target=self.accept_loop, daemon=True).start()
        threading.Thread(target=self.ping_loop, daemon=True).start()
        while self.srv is None:
            time.sleep(0.01)

    def listen(self):
        srv = socket.socket()
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if self.rcvbuf:
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, self.rcvbuf)
        srv.bind((self.addr, 6466))
        srv.listen(4)
        srv.settimeout(0.1)
        self.srv = srv

    def accept_loop(self):
        self.listen()
        while True:
            if self.refusing:
                # no listener: a connect is refused at once
                if self.srv.fileno() >= 0:
                    self.srv.close()
                time.sleep(0.05)
                continue
            if self.srv.fileno() < 0:
                self.listen()
            try:
                raw, _ = self.srv.accept()
            except (socket.timeout, OSError):
                continue
            raw.settimeout(None)
            try:
                conn = self.ctx.wrap_socket(raw, server_side=True)
            except ssl.SSLError:
                continue
            self.sessions += 1
            threading.Thread(target=self.serve, args=(conn, self.sessions), daemon=True).start()

    def kill(self):
        """The TV ends the current session"""
        c = self.conn
        if c:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def serve(self, conn, n):
        f = conn.makefile('rb')
        try:
            conn.sendall(CONFIGURE)
            f.read(read_varint(f))          # client configure
            conn.sendall(SET_ACTIVE + (PING if self.ping_in_handshake else b''))
            f.read(read_varint(f))          # client set_active
            if self.tls_close:
                time.sleep(self.close_after)
                conn.settimeout(2.0)
                try:
                    conn.unwrap().close()       # close_notify, then the TCP close
                except (OSError, ssl.SSLError):
                    conn.close()
                raise EOFError
            if self.power is not None:
                conn.sendall(ON if self.power else STANDBY)
            self.conn, self.conn_n = conn, n
            while True:
                while self.stall:
                    if self.reset:
                        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
                        conn.close()
                        raise EOFError
                    time.sleep(0.02)
                body = f.read(read_varint(f))
                field = body[0] >> 3 if body[0] < 0x80 else ((body[0] & 0x7F) | (body[1] << 7)) >> 3
                self.msgs.put((n, field, body))
                if self.ping_then_reset and field == 10:
                    self.ping_then_reset = False
                    conn.sendall(PING)
                    conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
                    conn.close()
                    raise EOFError
                if field == 10 and self.error_on_key is not None and body[3] == self.error_on_key:
                    conn.sendall(ERROR)
        except (EOFError, OSError, ssl.SSLError, IndexError):
            pass
        self.ended = n

    def set_power(self, on):
        wait_for(lambda: self.conn_n == self.sessions)
        self.power = on
        self.conn.sendall(ON if on else STANDBY)

    def ping_loop(self):
        while True:
            time.sleep(1)
            c = self.conn
            if c and not self.silent:
                try:
                    c.sendall(PING)
                except OSError:
                    pass

    def next(self, timeout=3.0, want=None):
        """Next message (skipping ping responses unless asked for), or None"""
        end = time.time() + timeout
        while time.time() < end:
            try:
                m = self.msgs.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                return None
            if want is None and m[1] == 9:
                continue
            if want is not None and m[1] != want:
                continue
            return m
        return None

    def conn_closed(self):
        return self.ended == self.sessions

    def drain(self):
        while not self.msgs.empty():
            self.msgs.get_nowait()


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


def send(cmd, action='tap', ts=None, host='127.0.0.1'):
    msg = {'plugin_id': 'android-tv', 'command': cmd, 'action': action,
           'ts': mono_ms() if ts is None else ts, 'config': {'host': host}}
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps(msg).encode(), SOCK)
    s.close()


def keepalive_ticks():
    """Keepalive timer of the plugin's socket to the fake TV, in 1/100 s (/proc/net/tcp), None
    when not armed. Another timer (an unacknowledged write) hides it for a moment: look a few times."""
    for _ in range(20):
        for line in open('/proc/net/tcp').read().splitlines()[1:]:
            f = line.split()
            if f[2] == '0100007F:1942' and f[3] == '01':   # to 127.0.0.1:6466, established
                tr, when = f[5].split(':')
                if tr == '02':
                    return int(when, 16)
        time.sleep(0.05)
    return None


def key(m):
    """(keycode, direction) of a RemoteKeyInject message, None for anything else"""
    if m is None or m[1] != 10:
        return None
    b = m[2]
    return b[3], b[5]


failures = []


def check(name, cond):
    print(('  PASS ' if cond else '  FAIL ') + name)
    if not cond:
        failures.append(name)


def wait_for(cond, timeout=3.0):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.02)
    return False


class Hub:
    """The Hub's side of the device state: its device list over HTTP, and the socket of the reports."""

    def __init__(self):
        self.devices, self.reads, self.reports = [], 0, []   # reports: (time, whole report)
        hub = self

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                hub.reads += 1
                out = json.dumps({'devices': hub.devices}).encode()
                self.send_response(200)
                self.send_header('Content-Length', str(len(out)))
                self.end_headers()
                self.wfile.write(out)

            def log_message(self, *a):
                pass

        srv = http.server.ThreadingHTTPServer(('127.0.0.1', 18089), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.path = os.path.join(WORK, 'hub.sock')
        if os.path.exists(self.path):
            os.unlink(self.path)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(self.path)
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            self.reports.append((time.time(), json.loads(self.sock.recv(8192))))

    def since(self, n):
        """The power per device of each report from the n-th on: on, off, or None (not known)"""
        out = []
        for _, r in self.reports[n:]:
            for s in r['states']:
                assert s['available'] == (s['power'] != 'unknown')
            out.append({s['device']: None if s['power'] == 'unknown' else s['power'] for s in r['states']})
        return out

    def becomes(self, want, timeout=1.6):
        """A new report with this state within the time (a change: 1.1 s between reports at most)"""
        n = len(self.reports)
        return wait_for(lambda: want in self.since(n), timeout)


def device(i, host='127.0.0.1', source='plugin', plugin='android-tv'):
    d = {'id': i, 'name': 'Device ' + i, 'plugin': plugin, 'commands': [{'name': 'Home', 'keyCode': 'Home'}],
         'config': {'host': host}}
    if source:
        d['stateSource'] = source
    return d


def start_plugin(paired, env):
    os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
    with open(os.path.join(WORK, 'data', 'state.txt'), 'w') as f:
        f.write('127.0.0.1 %d\n' % paired)
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    env = dict({k: v for k, v in os.environ.items() if k != 'HARMONY_HUB_SOCKET'}, **env)
    p = subprocess.Popen([BIN, SOCK], env=env, stdout=open(os.path.join(WORK, 'plugin.log'), 'a'),
                         stderr=subprocess.STDOUT)
    wait_for(lambda: os.path.exists(SOCK), 60)   # the first start generates the client key
    return p


def polo_server():
    """The pairing port of the TV, up to the PIN on its screen"""
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(CERT, KEY)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', 6467))
    srv.listen(1)

    def serve():
        conn = ctx.wrap_socket(srv.accept()[0], server_side=True)
        f = conn.makefile('rb')
        try:
            while True:
                f.read(read_varint(f))
                conn.sendall(framed(b'\x08\x02\x10\xc8\x01'))
        except (EOFError, OSError):
            pass
    threading.Thread(target=serve, daemon=True).start()


def state_tests():
    """Build: ATV_HEARTBEAT_MS 2000, ATV_ACTIVE_MS 4000, ATV_STATE_RETRY_MS 6000, _SOON_MS 400,
    _SOON_FOR_MS 3000, _REFUSED_MS 1000, _STABLE_MS 2000"""
    tv, hub = FakeTV(), Hub()
    on, off, unknown = {'1': 'on'}, {'1': 'off'}, {'1': None}

    start_plugin(0, {}).terminate()                  # makes the client key (which ends a pairing)
    time.sleep(1.5)

    # A Hub that takes no reports: nothing new at all
    hub.devices = [device('1')]
    plugin = start_plugin(1, {})
    wait_for(lambda: tv.sessions == 1)
    time.sleep(0.3)
    tv.kill()
    time.sleep(2.0)
    check('no HARMONY_HUB_SOCKET: no report, the device list not read, a lost session stays closed',
          not hub.reports and hub.reads == 0 and tv.sessions == 1)
    plugin.terminate()
    plugin.wait(5)

    # Not paired: no session is tried for the state
    env = {'HARMONY_HUB_SOCKET': hub.path}
    sessions = tv.sessions
    plugin = start_plugin(0, env)
    check('not paired: reported as not known', hub.becomes(unknown, 3))
    time.sleep(1.5)
    check('not paired: no session tried', tv.sessions == sessions)
    plugin.terminate()
    plugin.wait(5)

    hub.devices = [device('1', source=None), device('2', source='probe'), device('3', plugin='samsung-tv')]
    hub.reports.clear()
    sessions = tv.sessions
    plugin = start_plugin(1, env)
    try:
        wait_for(lambda: tv.sessions == sessions + 1)
        time.sleep(0.3)
        tv.kill()
        time.sleep(2.5)
        check('no device with this state source: no report, a lost session stays closed',
              not hub.reports and hub.reads >= 3 and tv.sessions == sessions + 1)

        hub.devices.append(device('1'))
        del hub.devices[0]
        check('state source plugin: a session without a key, reported as not known before the TV says it',
              hub.becomes(unknown, 3) and wait_for(lambda: tv.sessions == sessions + 2))
        time.sleep(2.5)
        check('and still so while the TV says nothing', set(map(str, hub.since(0))) == {str(unknown)})

        sessions = tv.sessions
        tv.set_power(True)
        check('the TV says on: reported within about 1 s', hub.becomes(on))
        tv.set_power(False)
        check('standby (an empty message): off', hub.becomes(off))
        tv.set_power(True)
        check('on again', hub.becomes(on))
        tv.conn.sendall(framed(b'\xc2\x02\x02\x08\x00'))
        check('standby with the false written out: off', hub.becomes(off))
        tv.conn.sendall(ON[:3])
        time.sleep(0.4)
        tv.conn.sendall(ON[3:])
        check('a message split over two TLS records: on', hub.becomes(on))
        tv.conn.sendall(PING + STANDBY + VOLUME)
        check('between other messages in one TLS record: off', hub.becomes(off))
        tv.set_power(True)
        hub.becomes(on)

        # damaged messages say nothing, and do not stop the plugin
        n = len(hub.reports)
        for bad in (b'\xc2\x02\x05\x08\x00', b'\xc2\x02\x01\x08', b'\xc2\x02', b'\xc3\x02\x00',
                    b'\xa2\x02' + varint(2 ** 64 - 12)):   # that length goes back to the message's start
            tv.conn.sendall(framed(bad))
        tv.drain()
        time.sleep(0.2)
        send('Home')
        check('damaged messages: the next key still goes out', key(tv.next(2.0)) == (3, 3))
        time.sleep(3)
        check('damaged messages: the state stays', hub.since(n) and all(s == on for s in hub.since(n)))
        check('one session for all of it', tv.sessions == sessions)

        # changes faster than the Hub takes reports: the last one gets there
        for p in (False, True, False, True):
            tv.set_power(p)
            time.sleep(0.1)
        check('fast changes: the last one is reported', wait_for(lambda: hub.since(0)[-1] == on, 1.6))
        tv.set_power(False)
        hub.becomes(off)

        n = len(hub.reports)
        time.sleep(7)
        got = hub.reports[n:]
        gaps = [b[0] - a[0] for a, b in zip(got, got[1:])]
        check('nothing changes: a heartbeat with the whole state', len(got) >= 2 and
              all(s == off for s in hub.since(n)) and all(1.8 < g < 3.3 for g in gaps))

        # the session ends and the TV is there: opened again at once, with no key and no "unknown".
        # Long enough after a report that the next one could go out at once.
        sessions, n = tv.sessions, len(hub.reports)
        wait_for(lambda: len(hub.reports) > n)
        time.sleep(1.3)
        n = len(hub.reports)
        tv.power = True
        tv.kill()
        check('session lost, TV there: the new session tells the state', hub.becomes(on, 3))
        check('session lost, TV there: one new session, never reported as not known',
              tv.sessions == sessions + 1 and unknown not in hub.since(n))

        # a new session that says nothing: what the last one said does not count any more
        time.sleep(2.2)                              # the session counts as stable
        tv.power = None
        tv.kill()
        check('a new session on which the TV says nothing: not known', hub.becomes(unknown, 5))
        tv.set_power(True)
        hub.becomes(on)

        # the TV leaves the network: not known, never "off"
        time.sleep(1)
        n = len(hub.reports)
        tv.refusing = True
        time.sleep(0.2)
        tv.kill()
        t0 = time.time()
        check('TV off the network: reported as not known', hub.becomes(unknown, 5))
        check('not before the short time a new session may take', time.time() - t0 > 2.5)
        check('and never as off', off not in hub.since(n))
        n = len(hub.reports)
        time.sleep(3)
        check('and the heartbeat goes on', len(hub.reports) > n)
        tv.refusing = False
        tv.power = False
        check('TV back: its state with no key', hub.becomes(off, 8))

        # after a command the TV is tried more often (it may be starting)
        time.sleep(4.2)                              # the last command is long ago
        tv.refusing = True
        time.sleep(0.2)
        tv.kill()
        time.sleep(1.5)
        sessions = tv.sessions
        send('Home')
        time.sleep(0.5)
        tv.refusing = False
        tv.power = True
        check('TV back soon after a command: a session within 2 s', wait_for(lambda: tv.sessions > sessions, 2))
        hub.becomes(on, 3)

        # a pairing is not disturbed by a session for the state
        tv.refusing = True
        time.sleep(0.2)
        tv.kill()
        polo_server()
        send('Home')
        send('', 'start_pair')
        time.sleep(0.5)
        sessions = tv.sessions
        tv.refusing = False
        time.sleep(1.8)
        check('no session for the state while a pairing runs', tv.sessions == sessions)
        send('', 'finish_pair')                      # no PIN: the pairing ends
        check('but after it', wait_for(lambda: tv.sessions > sessions, 7))
        hub.becomes(on, 3)

        # two devices at one address, and one without an address (the paired TV)
        hub.devices += [device('4'), device('5', host='')]
        check('devices with the same TV: all in one report', hub.becomes({'1': 'on', '4': 'on', '5': 'on'}, 3))
        tv.set_power(False)
        check('and all change', hub.becomes({'1': 'off', '4': 'off', '5': 'off'}))

        # a second TV whose state is reported: one session, so only the TV in use is known
        tv2 = FakeTV('127.0.0.2')
        tv2.power = True
        hub.devices = [device('6', host='127.0.0.2'), device('1')]
        check('second TV: the first keeps its session, the second is not known',
              hub.becomes({'6': None, '1': 'off'}, 3) and tv2.sessions == 0)
        n = len(hub.reports)
        time.sleep(4)
        check('a TV that is not known: the heartbeat only', 1 <= len(hub.reports) - n <= 2)
        send('Home', host='127.0.0.2')
        check('a key for the second TV: that one is known, the first is not', hub.becomes({'6': 'on', '1': None}))
        check('one session at a time', tv.conn_closed() and tv2.sessions == 1)
        sessions = tv.sessions
        time.sleep(5)
        check('and it stays with the TV used last', tv.sessions == sessions and not tv2.conn_closed())

        # a key-up owed to the first TV while the second one's state is reported: the way it is sent
        # stays (its tries close the other session), no session for the state comes between them
        send('Right', 'press')
        wait_for(lambda: tv.sessions > sessions)
        time.sleep(0.2)
        tv.refusing = True
        time.sleep(0.15)
        tv.kill()
        time.sleep(0.2)
        send('Right', 'release')
        time.sleep(0.2)
        send('Home', host='127.0.0.2')
        wait_for(tv2.conn_closed, 1)
        wait_for(lambda: not tv2.conn_closed(), 1)
        check('owed key-up: the other session is closed for it', wait_for(tv2.conn_closed, 6))
        sessions = tv2.sessions
        time.sleep(1.5)
        check('owed key-up: no session for the state meanwhile', tv2.sessions == sessions)
        tv.drain()
        tv.refusing = False
        check('owed key-up: sent first on the new session', key(tv.next(9)) == (22, 2))

        # a TV whose state is not reported is in use: it keeps the session, then the state gets it
        hub.devices = [device('1')]
        time.sleep(1)
        send('Home')
        time.sleep(0.5)
        tv.set_power(True)
        hub.becomes(on)
        send('Home', host='127.0.0.2')
        check('another TV in use: the state is not known', hub.becomes(unknown, 5))
        sessions, sessions2 = tv.sessions, tv2.sessions
        for _ in range(5):
            send('Home', host='127.0.0.2')
            time.sleep(1)
        check('another TV in use: it keeps the session', tv.sessions == sessions and tv2.sessions == sessions2)
        check('and gives it back once it is not used', hub.becomes(on, 8) and tv2.conn_closed())

        # Disconnect: closed until the next command, as ever
        time.sleep(0.5)
        sessions = tv.sessions
        send('Disconnect', 'press')
        send('Disconnect', 'release')
        check('Disconnect: not known', hub.becomes(unknown, 5) and tv.conn_closed())
        time.sleep(5)
        check('Disconnect: no session until the next command', tv.sessions == sessions)
        send('Home')
        check('the next command: known again', hub.becomes(on, 3))

        # a TV that ends every session at once is not asked again and again
        time.sleep(4.2)
        sessions = tv.sessions
        tv.tls_close, tv.close_after = True, 0.02
        tv.kill()
        time.sleep(9)
        n = tv.sessions - sessions
        check('a TV that ends every session: tried again after 1, 2, 4 s (%d sessions in 9 s)' % n, 3 <= n <= 5)
        hub.devices = [device('6', host='127.0.0.2')]
        check('that wait is not for another TV', hub.becomes({'6': 'on'}, 3))
        hub.devices = [device('1')]
        time.sleep(0.8)
        tv.tls_close = False
        send('Home')
        hub.becomes(on, 3)
        time.sleep(4.2)
        sessions = tv.sessions
        tv.tls_close = True
        tv.kill()
        time.sleep(4.5)
        check('after a session that lasted: from 1 s again', tv.sessions - sessions >= 3)
        tv.tls_close = False
        send('Home')
        hub.becomes(on, 3)

        # a TV that does not even refuse (its connection hangs) does not hold up the keys of another
        hole = socket.socket()
        hole.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        hole.bind(('127.0.0.4', 6466))
        hole.listen(0)
        fill = [socket.socket() for _ in range(4)]   # its queue is full: the next connect waits
        for f in fill:
            f.setblocking(False)
            f.connect_ex(('127.0.0.4', 6466))
        hub.devices = [device('7', host='127.0.0.4')]
        time.sleep(4.5)                              # no TV in use: the state is tried
        slow = 0
        for _ in range(3):
            t0 = time.time()
            tv2.drain()
            send('Home', host='127.0.0.2')
            m = tv2.next(3.0)
            slow = max(slow, time.time() - t0 if key(m) == (3, 3) else 9)
            send('Disconnect', host='127.0.0.2')
            time.sleep(0.2)
            send('NoSuchCommand', host='127.0.0.4')  # the TV in use: tried every 0.4 s for its state
            time.sleep(0.6)
        check('a TV that does not answer: keys of another TV go out at once (%.2f s)' % slow, slow < 0.5)

        gaps = [b[0] - a[0] for a, b in zip(hub.reports, hub.reports[1:])]
        check('never two reports within a second (%.2f s)' % min(gaps), min(gaps) >= 1.0)
        r = [x[1] for x in hub.reports]
        check('reporter, one session, seq going up',
              {x['reporter'] for x in r} == {'android-tv'} and len({x['session'] for x in r}) == 1 and
              all(b['seq'] > a['seq'] for a, b in zip(r, r[1:])))
    finally:
        plugin.terminate()
        rc = plugin.wait(5)
    check('stops on SIGTERM', rc == 0)
    print('android-tv state: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
    return 1 if failures else 0


if sys.argv[3:] == ['state']:
    sys.exit(state_tests())

tv = FakeTV()
# Debug lines on, by the flag file in the data folder (ATV_DATA_DIR is <work>/data in the test
# build): the way to turn them on for a plugin the Hub starts
os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
open(os.path.join(WORK, 'data', 'debug'), 'w').close()
log = open(os.path.join(WORK, 'plugin.log'), 'w')
plugin = subprocess.Popen([BIN, SOCK], stdout=log, stderr=subprocess.STDOUT)

try:
    for _ in range(600):                     # first start generates the client key
        if os.path.exists(SOCK):
            break
        time.sleep(0.1)
    time.sleep(0.3)

    send('Home')
    check('tap Home -> SHORT keycode 3', key(tv.next()) == (3, 3))
    # the session's socket is watched by TCP keepalive after 5 s idle (the kernel default is 2 h)
    ticks = keepalive_ticks()
    check('control session socket: keepalive armed within 5 s', ticks is not None and ticks <= 500)

    send('app:netflix')
    m = tv.next()
    check('app:netflix -> https://www.netflix.com/title',
          m is not None and m[1] == 90 and b'https://www.netflix.com/title' in m[2])
    send('app:netflix', 'release')
    check('release of an app command launches nothing', tv.next(0.8) is None)

    send('NoSuchCommand')
    send('Back')
    check('unknown command is skipped, next command goes through', key(tv.next()) == (4, 3))

    send('VolumeUp', 'press')
    check('press VolumeUp -> START_LONG', key(tv.next()) == (24, 1))
    t0 = time.time()
    m = tv.next(2.0)
    check('lost release -> END_LONG sent by the plugin within 1 s', key(m) == (24, 2) and time.time() - t0 < 1.0)

    send('VolumeUp', 'repeat', ts=mono_ms() - 5000)
    check('repeat queued 5 s ago is dropped', tv.next(0.8) is None)

    # a ping in the same TLS record as another message: the plugin must still answer it
    tv.drain()
    tv.conn.sendall(VOLUME + PING)
    check('ping sharing a TLS record is answered', tv.next(1.5, want=9) is not None)

    log.flush()
    check('debug flag file: every TV ping logged with the ms since the session started',
          re.search(r'\+\d+ ms: TV ping \d+ \(val1 7\), answered', open(os.path.join(WORK, 'plugin.log')).read()) is not None)

    tv.conn.sendall(BIG)
    time.sleep(0.3)
    sessions = tv.sessions
    send('Home')
    m = tv.next()
    check('message larger than the buffer is dropped, session kept', key(m) == (3, 3) and m[0] == sessions)

    tv.error_on_key = 20                      # DPAD_DOWN
    sessions = tv.sessions
    send('Down')
    key(tv.next())
    time.sleep(0.5)
    send('Up')
    m = tv.next()
    check('RemoteError -> new session, next command delivered', key(m) == (19, 3) and m[0] == sessions + 1)
    tv.error_on_key = None

    # A TV that never pings (a Shield measured on a Hub sent nothing for 15 s on every session):
    # the session stays while keys are used. The plugin used to replace it after 15 s of silence
    # (2.5 s in the old test build), and a replacement between a press and its release left the
    # key repeating on the TV.
    tv.silent = True
    tv.drain()
    sessions = tv.sessions
    got = []
    for _ in range(7):
        send('Left')
        got.append(tv.next(1.0))
        time.sleep(0.6)
    check('silent TV, keys in use for 7 s: every key delivered, no new session',
          all(key(m) == (21, 3) for m in got) and tv.sessions == sessions and all(m[0] == sessions for m in got))

    # A key held 3 s (press, repeats every 300 ms, release) on a silent TV: one session for all
    tv.drain()
    sessions = tv.sessions
    send('Right', 'press')
    for _ in range(10):
        time.sleep(0.3)
        send('Right', 'repeat')
    send('Right', 'release')
    msgs = []
    while True:
        m = tv.next(1.0)
        if m is None:
            break
        msgs.append(m)
    check('held key on a silent TV: no new session between press and release',
          tv.sessions == sessions and msgs and all(m[0] == sessions for m in msgs))
    check('held key on a silent TV: the release reaches the TV', msgs and key(msgs[-1]) == (22, 2))

    # A ping that comes in the same TLS record as the TV's last handshake message (BearSSL holds
    # it decrypted, poll() does not see it) is answered at once, with no other traffic: the TV
    # ends the session, the plugin opens a new one by itself (the TV is in use) and no command is
    # sent before the answer is checked (a command would read the ping on its own way out)
    tv.ping_in_handshake = True
    tv.drain()
    sessions = tv.sessions
    tv.kill()
    m = tv.next(2.0, want=9)
    check('ping in the handshake record is answered at once, with no command sent',
          m is not None and m[0] == sessions + 1)
    send('Home')                              # a command again: the next check needs the TV in use
    tv.next(1.0, want=10)                     # the Home key, so it is not taken for a later one
    tv.ping_in_handshake = False
    tv.silent = False
    time.sleep(0.3)
    tv.drain()

    # The TV ends the session while it is in use: the plugin opens a new one by itself, once
    sessions = tv.sessions
    tv.kill()
    time.sleep(1.0)
    check('session lost while in use -> one new session without a command', tv.sessions == sessions + 1)
    t0 = time.time()
    send('Left')
    m = tv.next()
    check('next key goes out on that session at once',
          key(m) == (21, 3) and m[0] == sessions + 1 and time.time() - t0 < 0.5)
    # Once per command: the Left above allows one more reconnect, a second loss right after it
    # gets none
    tv.kill()
    time.sleep(1.0)
    tv.kill()
    time.sleep(1.5)
    check('two session losses with no command between: one reconnect only', tv.sessions == sessions + 2)

    # A release after a failed connect: the TV went away after the press. The release does not
    # wait for the 3 s backoff, and when the TV does not answer it is sent once the TV is back.
    tv.drain()
    send('Right', 'press')
    m = tv.next()
    press_session = m[0] if m else -1
    tv.refusing = True
    time.sleep(0.2)
    tv.kill()
    time.sleep(0.3)
    send('Right', 'release')
    time.sleep(1.5)
    tv.refusing = False
    m = tv.next(4.0)
    check('release after a failed connect is sent once the TV answers',
          key(m) == (22, 2) and m[0] > press_session)

    # The key-up does not wait for the 3 s connect backoff: the TV is back right after a failed
    # connect, and the release goes out at once (the backoff, or the 1 s retry, would hold it)
    time.sleep(1.0)
    tv.drain()
    send('Right', 'press')
    m = tv.next()
    press_session = m[0] if m else -1
    tv.refusing = True
    time.sleep(0.1)
    tv.kill()                                 # the plugin's reconnect is refused: backoff
    time.sleep(0.2)
    send('Right', 'repeat')                   # still held (the 600 ms deadline must not fire)
    tv.refusing = False
    time.sleep(0.3)
    send('Right', 'repeat')                   # in the backoff: not sent
    time.sleep(0.2)
    t0 = time.time()
    send('Right', 'release')
    m = tv.next(3.0)
    check('key-up right after a failed connect does not wait for the backoff',
          key(m) == (22, 2) and m[0] > press_session and time.time() - t0 < 0.5)

    # A key-up already owed waits for its retry schedule: a key held meanwhile gives it one try on
    # its press, not one on every repeat (against a TV off the network each try blocks the plugin
    # for the 1.5 s connect timeout)
    time.sleep(1.0)
    tv.drain()
    send('Right', 'press')
    m = tv.next()
    tv.refusing = True
    time.sleep(0.1)
    tv.kill()
    time.sleep(0.3)
    send('Right', 'release')                  # refused: the key-up is owed
    time.sleep(0.3)
    log.flush()
    before = open(os.path.join(WORK, 'plugin.log')).read().count('cannot reach')
    send('Left', 'press')
    for _ in range(6):
        time.sleep(0.3)
        send('Left', 'repeat')
    time.sleep(0.2)
    log.flush()
    after = open(os.path.join(WORK, 'plugin.log')).read().count('cannot reach')
    send('Left', 'release')                   # (the retry schedule may try it again from here)
    check('owed key-up: another key held meanwhile tries it on its press only, not on every repeat',
          after - before == 1)
    tv.refusing = False
    m = tv.next(6.0)
    check('owed key-up: sent once the TV answers', key(m) == (22, 2))
    time.sleep(0.5)

    # The TV answers again before the next scheduled try: a new press goes out at once, after
    # the owed key-up (it does not wait for the schedule or the connect backoff)
    tv.drain()
    send('Right', 'press')
    tv.next()
    tv.refusing = True
    time.sleep(0.1)
    tv.kill()
    time.sleep(0.3)
    send('Right', 'release')                  # refused: owed, next try in 1 s
    tv.refusing = False
    time.sleep(0.2)
    t0 = time.time()
    send('Left', 'press')
    m1 = tv.next(2.0)
    m2 = tv.next(2.0)
    send('Left', 'release')
    tv.next()
    check('owed key-up: a new press sends it at once when the TV answers again, then the press',
          key(m1) == (22, 2) and key(m2) == (21, 1) and time.time() - t0 < 0.5)
    time.sleep(0.5)

    # Two TVs (a second fake TV on 127.0.0.2): one key down is tracked for both. A key going down
    # on the other TV while a key-up is owed to this one gets that key-up tried first, once (it
    # would be dropped otherwise); when this TV still does not answer, the drop is logged.
    tv2 = FakeTV('127.0.0.2')
    tv2.silent = True
    for answers in (True, False):
        tv.drain()
        tv2.drain()
        send('Right', 'press')
        tv.next()
        tv.refusing = True
        time.sleep(0.1)
        tv.kill()
        time.sleep(0.3)
        send('Right', 'release')              # refused: owed to 127.0.0.1
        time.sleep(0.1)
        tv.refusing = not answers
        time.sleep(0.15)
        send('Up', 'press', host='127.0.0.2')
        m2 = tv2.next()
        m1 = tv.next(0.5)
        send('Up', 'release', host='127.0.0.2')
        tv2.next()
        log.flush()
        dropped = 'key 22 release for 127.0.0.1 dropped' in open(os.path.join(WORK, 'plugin.log')).read()
        if answers:
            check('two TVs: an owed key-up goes out before a key goes down on the other TV',
                  key(m1) == (22, 2) and key(m2) == (19, 1) and not dropped)
        else:
            check('two TVs: the press on the other TV goes out while the first does not answer', key(m2) == (19, 1))
            check('two TVs: the dropped key-up of the first TV is logged', dropped)
        tv.refusing = False
        time.sleep(0.5)

    # A key-up owed to a TV while a session to another TV is open: the try waits while that TV
    # is in use (a command less than 2 s ago), then the other session is closed for it
    tv.drain()
    tv2.drain()
    send('Right', 'press')
    tv.next()
    tv.refusing = True
    time.sleep(0.1)
    tv.kill()
    time.sleep(0.3)
    send('Right', 'release')                  # refused: owed to 127.0.0.1
    time.sleep(0.1)
    send('Home', host='127.0.0.2')            # session to the other TV
    tv2.next()
    tv.refusing = False
    sessions2 = tv2.sessions
    for _ in range(4):                        # the other TV stays in use for 2 s
        time.sleep(0.5)
        send('Home', host='127.0.0.2')
        tv2.next()
    check('two TVs: an owed key-up waits while the other TV is in use',
          tv.next(0.1) is None and tv2.sessions == sessions2)
    m = tv.next(5.0)
    check('two TVs: then the other TV\'s session is closed and the owed key-up goes out',
          key(m) == (22, 2) and tv2.conn_closed())
    send('Home', host='127.0.0.2')
    check('two TVs: the other TV\'s next command opens its session again', key(tv2.next()) == (3, 3))
    time.sleep(0.3)

    # The TV resets the session right after a ping: the answer cannot be written, and the
    # session is ended at once (logged), not at the next read or write. Channel digits go out
    # 100 ms apart without reading the session: the reset is in before the plugin reads the ping
    # (before the second digit), so its answer cannot be written (no race with the reset).
    tv.drain()
    tv.silent = True
    tv.ping_then_reset = True
    send('channel:12')
    tv.next()
    time.sleep(0.6)
    log.flush()
    check('ping answer not written: logged and the session ended',
          re.search(r'answer to TV ping \d+ not written, session lost', open(os.path.join(WORK, 'plugin.log')).read())
          is not None)
    tv.silent = False

    # Another key goes down while a held key's TV stops answering: the held key's up is tried
    # once (it was tried twice, each try waiting for a connect when the TV is off the network)
    tv.drain()
    send('Right', 'press')
    tv.next()
    tv.refusing = True
    time.sleep(0.1)
    tv.kill()
    time.sleep(0.3)
    log.flush()
    before = open(os.path.join(WORK, 'plugin.log')).read().count('cannot reach')
    send('Left', 'press')
    time.sleep(0.3)
    log.flush()
    after = open(os.path.join(WORK, 'plugin.log')).read().count('cannot reach')
    send('Left', 'release')
    check('another key goes down: the held key-up is tried once on a TV that does not answer',
          after - before == 1)
    tv.refusing = False
    check('another key goes down: that key-up reaches the TV once it answers', key(tv.next(6.0)) == (22, 2))
    time.sleep(0.5)
    tv.drain()

    # A key-up the TV's TCP never acknowledged: the TV stops reading (its receive window fills,
    # what the plugin writes stays in its socket), then resets the session. The plugin sends the
    # key-up again, first on the next session. (A TV that leaves the network has the same effect
    # through the TCP timeout; loopback cannot drop packets.)
    tv3 = FakeTV('127.0.0.3', rcvbuf=2048)
    tv3.silent = True
    send('Home', host='127.0.0.3')
    m = tv3.next()
    s3 = m[0] if m else -1
    tv3.stall = True
    for _ in range(200):                      # fills the TV's window
        send('Home', host='127.0.0.3')
    send('Right', 'press', host='127.0.0.3')
    send('Right', 'release', host='127.0.0.3')
    time.sleep(0.3)
    tv3.reset = True
    for _ in range(100):
        if tv3.ended == s3:
            break
        time.sleep(0.02)
    tv3.stall = tv3.reset = False
    m = tv3.next(3.0)
    while m is not None and m[0] == s3:       # what the TV read before it stopped
        m = tv3.next(3.0)
    check('key-up never acknowledged by the TV: sent first on the next session',
          key(m) == (22, 2) and m[0] == s3 + 1)
    log.flush()
    check('key-up never acknowledged by the TV: logged',
          'key 22 release not acknowledged by the TV before the session ended, sending it again'
          in open(os.path.join(WORK, 'plugin.log')).read())
    time.sleep(0.5)

    # The plugin's own release (no release from the Hub within 600 ms) during the backoff of a
    # failed connect is not dropped either
    time.sleep(1.0)
    tv.drain()
    send('Right', 'press')
    m = tv.next()
    press_session = m[0] if m else -1
    tv.refusing = True
    time.sleep(0.2)
    tv.kill()
    time.sleep(0.1)
    send('Home')                              # connect refused: the backoff starts
    time.sleep(2.0)                           # the 600 ms hold deadline passes meanwhile
    tv.refusing = False
    m = tv.next(4.0)
    check('safety release during the connect backoff is sent once the TV answers',
          key(m) == (22, 2) and m[0] > press_session)
    log.flush()
    # its own line with the outcome (the VolumeUp check above already logged one for key 24)
    check('safety release result logged',
          re.search(r'key 22 had no repeat or release for 600 ms, released it: key-up (sent|owed)',
                    open(os.path.join(WORK, 'plugin.log')).read()) is not None)
    time.sleep(0.5)

    # the plugin socket never blocks the sender: a burst while the plugin is busy is absorbed
    t0 = time.time()
    for _ in range(50):
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            s.setblocking(False)
            s.sendto(b'{"command":"Home","action":"repeat","ts":1}', SOCK)
            s.close()
        except BlockingIOError:
            pass
    check('burst of 50 sends returns at once', time.time() - t0 < 0.5)
    time.sleep(1.0)
    tv.drain()

    # Connect / Disconnect: the control session alone, no key sent
    send('Home')
    tv.next()
    send('Disconnect')
    time.sleep(0.5)
    check('Disconnect closes the session', tv.conn_closed())
    sessions = tv.sessions
    send('Connect')
    time.sleep(0.8)
    check('Connect opens a session and sends no key', tv.sessions == sessions + 1 and tv.next(0.5) is None)
    send('Connect', 'release')
    send('Connect')
    time.sleep(0.5)
    check('Connect while connected keeps the session', tv.sessions == sessions + 1)
    send('Home')
    m = tv.next()
    check('the next key uses the session Connect opened', key(m) == (3, 3) and m[0] == sessions + 1)
    # The TV ends a session with a TLS close_notify: the session end names it
    send('Disconnect')
    time.sleep(0.3)
    tv.tls_close = True
    send('Connect')
    time.sleep(2.0)                           # the reconnect once gets the same, then nothing
    tv.tls_close = False
    log.flush()
    check('TLS close from the TV: session end logged with that reason',
          re.search(r'ended after \d+ ms \(TLS close from the TV\)', open(os.path.join(WORK, 'plugin.log')).read())
          is not None)
    # those sessions got no message: the line says so instead of a "last one" time
    check('session end with no message from the TV: logged as such',
          re.search(r'\(TLS close from the TV\): no message from the TV$', open(os.path.join(WORK, 'plugin.log')).read(),
                    re.M) is not None)
    send('PowerOn', 'press')
    send('PowerOn', 'release')
    m = tv.next()
    # keycode 224 is a two-byte varint (e0 01): key() reads one-byte codes only
    check('PowerOn on a TV that answers: one wake key (224)',
          m is not None and m[1] == 10 and m[2][2:7] == b'\x08\xe0\x01\x10\x03' and tv.next(0.5) is None)
    tv.drain()

    # another device answering on the TV's address with a different key is refused
    cert2, key2 = os.path.join(WORK, 'tv2.pem'), os.path.join(WORK, 'tv2.key')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', key2, '-out', cert2,
                    '-days', '2', '-subj', '/CN=impostor'], check=True, capture_output=True)
    ctx2 = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx2.load_cert_chain(cert2, key2)
    tv.ctx = ctx2
    tv.conn.shutdown(socket.SHUT_RDWR)
    time.sleep(0.5)
    send('Home')
    check('TV with a different key: no command delivered', tv.next(2.0) is None)
    log.flush()
    check('TV with a different key: refusal logged', 'different key' in open(os.path.join(WORK, 'plugin.log')).read())
finally:
    plugin.terminate()
    plugin.wait(5)
    log.close()

print('android-tv fake TV: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
