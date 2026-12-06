#!/usr/bin/env python3
"""End-to-end check of the android-tv plugin against a fake TV (TLS on 127.0.0.1:6466).

Build the plugin for the host with a scratch data dir, then run:
  gcc -DATV_DATA_DIR='"<dir>"' -I<bearssl>/inc -I<repo>/common android_tv.c <host libbearssl.a> -o <bin>
  python3 test_fake_tv.py <bin> <dir>
Needs openssl on PATH (makes the fake TV's certificate).
"""
import os, re, socket, ssl, struct, subprocess, sys, threading, time, json, queue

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
BIG = framed(b'\xa2\x02\x83\x10' + b'y' * 2051)                             # larger than the plugin buffer


class FakeTV:
    """Accepts sessions, answers the handshake, records every message the plugin sends."""

    def __init__(self, addr='127.0.0.1', rcvbuf=0):
        self.addr = addr
        self.rcvbuf = rcvbuf            # small receive buffer: a TV that stops reading fills it soon
        self.msgs = queue.Queue()       # (session number, top field, payload)
        self.sessions = 0
        self.ended = 0                  # number of the last session the plugin closed
        self.conn = None
        self.silent = False             # stop pinging
        self.error_on_key = None        # keycode that makes the TV answer with RemoteError
        self.refusing = False           # TV off the network: connections refused
        self.ping_in_handshake = False  # a ping in the same TLS record as the TV's set_active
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
                time.sleep(0.2)
                conn.settimeout(2.0)
                try:
                    conn.unwrap().close()       # close_notify, then the TCP close
                except (OSError, ssl.SSLError):
                    conn.close()
                raise EOFError
            self.conn = conn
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


tv = FakeTV()
# Debug lines on, by the flag file in the data folder (ATV_DATA_DIR is <work>/data in the test
# build): the way to turn them on for a plugin the Hub starts
os.makedirs(os.path.join(WORK, 'data'), exist_ok=True)
open(os.path.join(WORK, 'data', 'debug'), 'w').close()
log = open(os.path.join(WORK, 'plugin.log'), 'w')
plugin = subprocess.Popen([BIN, SOCK], stdout=log, stderr=subprocess.STDOUT)
failures = []


def check(name, cond):
    print(('  PASS ' if cond else '  FAIL ') + name)
    if not cond:
        failures.append(name)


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
