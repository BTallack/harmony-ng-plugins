#!/usr/bin/env python3
"""samsung-tv against a fake Samsung TV: wss on 127.0.0.1:8002 (Allow prompt, token), REST on
8001 (PowerState). Then the state reports, with a fake Hub (device list on 18089, state socket) and
fake TVs on 127.0.0.x:8001. Usage: test_fake_samsung.py <samsung_tv binary> <work dir> [keys|state]
(only this half: they can run at the same time, each in its own network)"""
import base64, http.server, json, os, queue, socket, sys, threading, time
from urllib.parse import quote
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
ONLY = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PART', '')   # keys or state; both without it
TOKEN = '11223344'


class TV:
    mode = 'prompt'      # prompt: wait for allow(); deny; auto: connect at once
    power = 'on'
    gets = 0             # info pages asked for
    model = '19_FAKE_QTV'   # the info page's "model" (a 2019 TV, as the QE65Q90R reports it)
    msgs = queue.Queue()
    pending = []

    @classmethod
    def next(cls, timeout=2.0):
        try:
            return cls.msgs.get(timeout=timeout)
        except queue.Empty:
            return None


# As the real TV: the connect event lists the clients it knows, each with its own token, before
# the token it issues to this connection (data.token, only when it issues one)
OTHER = {'attributes': {'name': 'W0hvbWUgQXNzaXN0YW50XSBUZXN0', 'token': '99999999'},
         'deviceName': 'W0hvbWUgQXNzaXN0YW50XSBUZXN0', 'id': 'other', 'isHost': False}


def connect_event(issue):
    me = {'attributes': {'name': 'SGFybW9ueSBIdWI=', 'token': TOKEN}, 'deviceName': 'SGFybW9ueSBIdWI=', 'id': 'x'}
    data = {'clients': [OTHER, me], 'id': 'x'}
    if issue:
        data['token'] = TOKEN
    return {'event': 'ms.channel.connect', 'data': data}


def on_open(c):
    if 'token=' + TOKEN in c.path:
        c.send(connect_event(False))
    elif TV.mode == 'auto':
        c.send(connect_event(True))
    elif TV.mode == 'deny':
        c.send({'event': 'ms.channel.unauthorized'})
    else:
        TV.pending.append(c)


def allow():
    for c in TV.pending:
        c.send(connect_event(True))
    TV.pending.clear()


def on_text(c, text):
    m = json.loads(text)
    if m['params'].get('event') != 'ed.installedApp.get':   # a TV that does not send its list of apps
        TV.msgs.put(m)


class Rest(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        TV.gets += 1
        if TV.power is None:    # asleep: no answer
            return
        body = json.dumps({'device': {'PowerState': TV.power, 'name': 'Fake', 'model': TV.model,
                                      'modelName': 'QE65Q90RATXZT'}}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


# the Hub: its device list, and the socket the state reports go to
hub_devices = [{'id': '1', 'name': 'TV', 'plugin': 'samsung-tv', 'stateSource': 'plugin', 'commands': [],
                'config': {'host': '127.0.0.1', 'port': 8002}}]
hub_asked = 0


class HubList(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        global hub_asked
        hub_asked += 1
        body = json.dumps({'devices': hub_devices}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', 18089), HubList).serve_forever, daemon=True).start()

srv = FakeWsServer(8002, WORK, tls=True, on_open=on_open, on_text=on_text)
rest = http.server.HTTPServer(('127.0.0.1', 8001), Rest)
threading.Thread(target=rest.serve_forever, daemon=True).start()
p = Plugin(BIN, WORK, 'samsung-tv')
cfg = {'host': '127.0.0.1', 'port': 8002, 'mac': 'AA:BB:CC:00:11:22'}


def name_q(name):
    """The client name as the TV wants it in the query: base64, URL-encoded"""
    return 'name=' + quote(base64.b64encode(name.encode()).decode(), safe='')


def key(m):
    return m and m.get('method') == 'ms.remote.control' and (m['params']['Cmd'], m['params']['DataOfCmd'])


class Skip(Exception):
    pass


try:
    if ONLY == 'state':
        raise Skip
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', port=8002, timeout_s=20)
    time.sleep(1.0)
    check('pairing: no answer before Allow', p.status(0.2) is None and len(TV.pending) == 1)
    allow()
    st = p.status()
    check('pairing: done after Allow', st and st['ok'] and st['stage'] == 'done')
    # HDMI inputs as infrared are a combined device's job (device template), not the plugin's:
    # pairing a 2019 TV reports neither an hdmi_via_ir setting nor the model year
    check('pairing reports no hdmi_via_ir and no model year',
          st and 'config' not in st and 'hdmi_via_ir' not in json.dumps(st) and '2019' not in st.get('message', '')
          and st.get('message', '').startswith('Remote paired.'))
    check('pairing: token saved', open(os.path.join(p.data, 'token-127.0.0.1')).read().strip() == TOKEN)

    check('no hub_name from the Hub (older firmware): registered as Harmony-NG Hub',
          name_q('Harmony-NG Hub') in srv.conns[-1].path)

    time.sleep(1.5)
    check('no HARMONY_HUB_SOCKET (older firmware): the device list and the TV are asked by the pairing only',
          hub_asked == 1 and TV.gets == 1)

    p.send('Home', config=cfg)
    check('tap Home -> Click KEY_HOME', key(TV.next()) == ('Click', 'KEY_HOME'))

    # the TV pings every ~6 s; the connection must survive it (it used to wait for a next frame
    # after the pong, ran into the 2 s socket timeout and closed)
    n = len(srv.conns)
    for c in srv.open_conns():
        c.ping()
    time.sleep(3.0)
    check('a ping from the TV keeps the connection', len(srv.open_conns()) == 1 and len(srv.conns) == n
          and not p.logged('the TV closed the connection'))
    p.send('Info', config=cfg)
    check('after the ping, the next key goes on the same connection',
          key(TV.next()) == ('Click', 'KEY_INFO') and len(srv.conns) == n)

    p.send('VolumeUp', 'press', config=cfg)
    p.send('VolumeUp', 'repeat', config=cfg)
    p.send('VolumeUp', 'repeat', config=cfg)
    p.send('VolumeUp', 'release', config=cfg)
    got = [key(TV.next()), key(TV.next())]
    check('hold VolumeUp -> Press, Release (repeats kept by the TV)',
          got == [('Press', 'KEY_VOLUP'), ('Release', 'KEY_VOLUP')] and TV.next(0.5) is None)

    p.send('Down', 'press', config=cfg)
    t0 = time.time()
    got = [key(TV.next()), key(TV.next())]
    check('lost release -> Release by the plugin within 1 s',
          got == [('Press', 'KEY_DOWN'), ('Release', 'KEY_DOWN')] and time.time() - t0 < 1.5)

    p.send('app:netflix', 'press', config=cfg)
    p.send('app:netflix', 'release', config=cfg)
    m = TV.next(4)
    check('app:netflix -> ed.apps.launch 3201907018807 once',
          m and m['params']['event'] == 'ed.apps.launch' and m['params']['data']['appId'] == '3201907018807'
          and TV.next(0.5) is None)

    p.send('HDMI 1', config=cfg)
    check('HDMI 1 goes to the TV over the network -> Click KEY_HDMI1', key(TV.next()) == ('Click', 'KEY_HDMI1'))

    p.send('text:héllo', config=cfg)
    m = TV.next()
    check('text -> SendInputString base64', m and m['params']['TypeOfRemote'] == 'SendInputString'
          and base64.b64decode(m['params']['Cmd']).decode() == 'héllo')

    TV.power = 'on'
    p.send('PowerOn', config=cfg)
    check('PowerOn while on: nothing', TV.next(0.8) is None)
    p.send('PowerOff', config=cfg)
    check('PowerOff while on -> KEY_POWER', key(TV.next()) == ('Click', 'KEY_POWER'))
    TV.power = 'standby'
    p.send('PowerOff', config=cfg)
    check('PowerOff in standby: nothing', TV.next(0.8) is None)
    p.send('PowerOn', config=cfg)
    check('PowerOn in standby -> KEY_POWER', key(TV.next()) == ('Click', 'KEY_POWER'))
    TV.power = 'on'

    p.send('Disconnect', config=cfg)
    check('Disconnect closes the connection', wait_for(lambda: not srv.open_conns()))
    n = len(srv.conns)
    p.send('Connect', config=cfg)
    check('Connect opens one and sends nothing', wait_for(lambda: len(srv.open_conns()) == 1)
          and len(srv.conns) == n + 1 and TV.next(0.5) is None)

    for c in srv.open_conns():
        c.close()
    time.sleep(0.3)
    p.send('Back', config=cfg)
    check('TV closed the connection -> next key reconnects with the token', key(TV.next()) == ('Click', 'KEY_RETURN'))

    # idle past IDLE_PING_MS (1.5 s in the test build): a ping checks the link before the send
    time.sleep(2.0)
    n = len(srv.conns)
    p.send('Up', config=cfg)
    check('after idle, ping answered -> same connection', key(TV.next()) == ('Click', 'KEY_UP') and len(srv.conns) == n)
    srv.answer_pings = False
    time.sleep(2.0)
    p.send('Left', config=cfg)
    m = key(TV.next(4))
    srv.answer_pings = True
    check('after idle, no pong -> new connection, key delivered', m == ('Click', 'KEY_LEFT') and len(srv.conns) == n + 1)

    p.send('NoSuchKey', config=cfg)
    p.send('KEY_SOURCE', config=cfg)
    check('unknown command skipped, raw KEY_ passes', key(TV.next()) == ('Click', 'KEY_SOURCE'))

    # the Hub's name (settings Hub Name) is the name the TV shows; a rename registers it anew
    n = len(srv.conns)
    p.send('Home', config=cfg, hub_name='Harmony Living')
    m = key(TV.next(4))
    check('a new Hub name -> a new connection under that name, key delivered',
          m == ('Click', 'KEY_HOME') and len(srv.conns) == n + 1 and name_q('Harmony Living') in srv.conns[-1].path)
    p.send('Back', config=cfg, hub_name='Harmony Living')
    check('the same name again keeps that connection', key(TV.next()) == ('Click', 'KEY_RETURN') and len(srv.conns) == n + 1)

    # a TV that fell asleep leaves its connection open, and its last ping is only seconds old:
    # PowerOn must not take that connection for a TV that is on (seen on a QE65Q90R, which stops
    # answering 33 s after PowerOff)
    for c in srv.open_conns():
        c.ping()
    time.sleep(0.3)
    TV.power = None
    n = len(srv.conns)
    p.send('PowerOn', config=dict(cfg, mac='AA:BB:CC:00:11:33'))
    wakes = lambda: open(p.log_path).read().count('Wake-on-LAN sent to the device')     # no MAC address in the log
    check('PowerOn on a TV asleep behind an open connection -> Wake-on-LAN',
          wait_for(lambda: wakes() == 1, 4) and TV.next(0.3) is None)
    TV.power = 'on'
    p.send('Up', config=cfg)
    check('the next key goes on a new connection', key(TV.next(4)) == ('Click', 'KEY_UP') and len(srv.conns) == n + 1)

    # the TV off the network: PowerOn goes out as Wake-on-LAN
    off = dict(cfg, host='127.0.0.2')
    p.send('PowerOn', config=off)
    check('PowerOn on a TV off the network -> Wake-on-LAN',
          wait_for(lambda: wakes() >= 2, 6))

    # an older TV: the same answer (no setting, no model year)
    TV.model = '17_FAKE_UHD'
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', port=8002, timeout_s=20)
    time.sleep(0.5)
    allow()
    st = p.status()
    check('pairing a 2017 TV reports no hdmi_via_ir and no model year',
          st and st['ok'] and 'config' not in st and st.get('message', '').startswith('Remote paired.'))
    TV.model = '19_FAKE_QTV'

    # a TV set by its name: the name server is slow, or does not answer. Nothing else waits for it.
    for kind in ('token-', 'tv-'):
        end = '.pin' if kind == 'tv-' else ''
        with open(os.path.join(p.data, kind + 'slow-1.test' + end), 'w') as f:
            f.write(open(os.path.join(p.data, kind + '127.0.0.1' + end)).read())
    while TV.next(0.2):
        pass
    p.send('Up', config=cfg)
    check('a key to the TV with an address', key(TV.next(4)) == ('Click', 'KEY_UP'))
    slow, dead, t = dict(cfg, host='slow-1.test'), dict(cfg, host='dead.test'), time.time()
    p.send('Home', action='press', config=slow)
    p.send('Home', action='release', config=slow)
    p.send('Left', config=dead)
    p.send('Right', config=cfg)
    m = key(TV.next(4))
    check('names are looked up: the key to the other TV does not wait (%.2f s)' % (time.time() - t), m == ('Click', 'KEY_RIGHT') and time.time() - t < 0.4)
    m = [key(TV.next(4)), key(TV.next(4))]
    check('then the keys to the slow name, in their order (%.1f s)' % (time.time() - t), m == [('Press', 'KEY_HOME'), ('Release', 'KEY_HOME')] and 1 < time.time() - t < 3)
    t = time.time()
    p.send('Up', config=slow)
    check('the address is known now (%.2f s)' % (time.time() - t), key(TV.next(4)) == ('Click', 'KEY_UP') and time.time() - t < 0.4)
    check('the name nobody answers for is given up', wait_for(lambda: p.logged('KEY_LEFT not sent'), 4))
    t = time.time()
    p.send('Left', config=dead)
    p.send('Down', config=cfg)
    check('and not looked up for each key', key(TV.next(4)) == ('Click', 'KEY_DOWN') and time.time() - t < 0.9)

    # the manifest: no infrared in the plugin; HDMI 1-4 stay plain plugin commands
    man = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')))
    dd = man['device_definition']
    check('manifest: no hdmi_via_ir setting', all(f.get('key') != 'hdmi_via_ir' for f in dd['config_fields']))
    check('manifest: no irKeyCode, irWhen or hdmi_via_ir anywhere',
          not any(w in json.dumps(man) for w in ('irKeyCode', 'irWhen', 'hdmi_via_ir')))
    hdmi = {c['name']: c for c in dd['default_commands'] if c['name'].startswith('HDMI ')}
    check('manifest: HDMI 1-4 are plain plugin commands',
          all(hdmi.get('HDMI %d' % i) == {'name': 'HDMI %d' % i, 'keyCode': 'PLUGIN:samsung-tv:HDMI %d' % i}
              for i in range(1, 5)))

    TV.mode = 'deny'
    os.unlink(os.path.join(p.data, 'token-127.0.0.1'))
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', port=8002, timeout_s=20)
    st = p.status()
    check('pairing denied on the TV -> error', st and not st['ok'] and st['stage'] == 'error')
except Skip:
    pass
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)


if ONLY == 'keys':
    print('samsung-tv fake TV: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
    sys.exit(1 if failures else 0)


# ---- The power state for the Hub ----

class Host:
    """A TV's port 8001. says: the PowerState, None for an answer without one, 'error' for HTTP 500,
    'hang' for no answer. drop: that many connections are closed without an answer first."""

    def __init__(self, ip, says='on'):
        self.ip, self.says, self.drop, self.gets, self.last, self.srv, self.jam = ip, says, 0, 0, 0, None, []
        self.start()

    def start(self, backlog=16):
        self.stop()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((self.ip, 8001))
        self.srv.listen(backlog)
        if backlog:
            threading.Thread(target=self.serve, args=(self.srv,), daemon=True).start()

    def stop(self):
        """Nothing listens: a connection is refused"""
        for s in self.jam:
            s.close()
        self.jam = []
        if self.srv:
            try:
                self.srv.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.srv.close()
        self.srv = None

    def sleep(self):
        """As a TV asleep: a connection gets no answer at all (the queue of the port is full)"""
        self.start(0)
        for _ in range(3):
            s = socket.socket()
            s.setblocking(False)
            s.connect_ex((self.ip, 8001))
            self.jam.append(s)

    def serve(self, srv):
        while True:
            try:
                c, _ = srv.accept()
            except OSError:
                return
            threading.Thread(target=self.answer, args=(c,), daemon=True).start()

    def answer(self, c):
        try:
            c.settimeout(5)
            if not c.recv(2048).startswith(b'GET /api/v2/ HTTP/1.1\r\n'):
                return
            self.gets += 1
            says = self.says
            if self.drop:
                self.drop -= 1
                return
            if says == 'hang':
                c.recv(1)
                return
            body = json.dumps({'device': dict({'name': 'Fake'}, **({'PowerState': says} if says else {}))}).encode()
            c.sendall(b'HTTP/1.1 %s\r\nContent-Length: %d\r\n\r\n' % (b'500 Error' if says == 'error' else b'200 OK', len(body)))
            time.sleep(0.02)   # the body comes later than the headers
            c.sendall(body)
            self.last = time.time()
        except OSError:
            pass
        finally:
            c.close()


class Reports:
    """The Hub's end of HARMONY_HUB_SOCKET: every report with the time it came"""

    def __init__(self, path):
        self.path, self.all, self.sock = path, [], None
        self.open()

    def open(self):
        if os.path.exists(self.path):
            os.unlink(self.path)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(self.path)
        threading.Thread(target=self.read, args=(self.sock,), daemon=True).start()

    def close(self):
        os.unlink(self.path)

    def read(self, sock):
        while True:
            m = json.loads(sock.recv(8192))
            self.all.append((time.time(), m, {s['device']: s for s in m['states']}))

    def since(self, t):
        return [r for r in list(self.all) if r[0] > t]

    def said(self, t, dev='1'):
        """What the reports after t say of a device, repeats left out"""
        out = []
        for _, _, s in self.since(t):
            v = s.get(dev) and (s[dev]['available'], s[dev]['power'])
            if not out or out[-1] != v:
                out.append(v)
        return out

    def wait(self, want, timeout, dev='1', t=None):
        """Seconds until a report from now on (or after t) says want of a device, None when none does"""
        t = t or time.time()
        def found():
            return next((r[0] - t for r in self.since(t) if r[2].get(dev) and (r[2][dev]['available'], r[2][dev]['power']) == want), None)
        wait_for(lambda: found() is not None, timeout)
        return found()

    def next(self, timeout=5):
        """Waits for a new report: its time"""
        n = len(self.all)
        wait_for(lambda: len(self.all) > n, timeout)
        return self.all[-1][0]


ON, OFF, UNSURE, UNKNOWN = (True, 'on'), (True, 'off'), (True, 'unknown'), (False, 'unknown')


def device(i, host, **more):
    return dict({'id': i, 'name': 'TV ' + i, 'plugin': 'samsung-tv', 'stateSource': 'plugin', 'commands': [{'name': 'Up'}],
                 'config': {'host': host, 'port': 8002, 'mac': ''}}, **more)


def within(name, took, limit):
    check('%s (%s s)' % (name, 'no report' if took is None else '%.1f' % took), took is not None and took <= limit)


def event(p, name, data):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': name, 'data': data}, separators=(',', ':')).encode(), p.sock)
    s.close()


sent = {'device': '1', 'command': 'PowerOn', 'transport': 'ir', 'action': 'tap', 'origin': 'activity'}
rest.shutdown()
rest.server_close()
WORK2 = os.path.join(WORK, 's')   # short: a socket's path has 107 characters at most
os.makedirs(os.path.join(WORK2, 'data'), exist_ok=True)
hub = Reports(os.path.join(WORK2, 'hub.sock'))
net_down = os.path.join(WORK2, 'net_down')
tv, tv3 = Host('127.0.0.1'), Host('127.0.0.3')
hub_devices[:] = [device('1', '127.0.0.1'), device('2', '127.0.0.1', stateSource='assumed'), device('7', '127.0.0.1', plugin='lg-webos')]
TV.mode = 'auto'
conns = len(srv.conns)
t = time.time()
p = Plugin(BIN, WORK2, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path, 'TEST_NET_DOWN': net_down})
try:
    within('TV on: reported on', hub.wait(ON, 3, t=t), 0.7)
    check('the first report says so already', hub.said(0) == [ON])
    e = hub.all[0][1]['states']
    check('only the device whose stateSource is this plugin, and only its power',
          len(e) == 1 and e[0]['device'] == '1' and all(v is None for k, v in e[0].items() if k not in ('device', 'available', 'power')))
    tv.says = 'standby'
    within('switched off with its own remote (standby): off', hub.wait(OFF, 4), 1.8)
    tv.says = 'on'
    within('and on again', hub.wait(ON, 4), 1.8)

    t, n = hub.next(), tv.gets
    time.sleep(5.5)
    check('nothing changes: the report is repeated (%d in 5.5 s)' % len(hub.since(t)), len(hub.since(t)) == 2 and hub.said(t) == [ON])
    check('and the TV asked at its interval (%d in 5.5 s)' % (tv.gets - n), 10 <= tv.gets - n <= 15)

    # polls that fail: one, then twice two in a row
    t = time.time()
    n = tv.gets
    wait_for(lambda: tv.gets > n)
    tv.stop()
    time.sleep(0.6)
    tv.start()
    time.sleep(1.5)
    n = tv.gets
    tv.drop = 2
    wait_for(lambda: tv.gets == n + 3)
    tv.drop = 2
    time.sleep(3)
    check('one missed poll is not off, nor are two in a row', hub.said(t) == [ON])

    # asleep without a word. The next repeat would be due while polls fail already: it has to wait
    t = hub.next()
    time.sleep(1.2)
    tv.sleep()
    s = time.time()
    within('TV silent: off', hub.wait(OFF, 6), 3.2)
    check('not before three polls failed', hub.since(s)[0][0] - tv.last > 1.2)
    check('and no "on" is repeated while they fail', hub.said(s) == [OFF])
    tv.start()
    within('TV back on: on', hub.wait(ON, 5), 2.6)
    tv.stop()
    within('connections refused: off', hub.wait(OFF, 6), 3.2)
    time.sleep(1.5)

    # a TV that answers without a PowerState is never called off, a silent one is
    tv.says = None
    tv.start()
    within('TV without PowerState: there, power not known', hub.wait(UNSURE, 6), 4.5)
    t, n = time.time(), tv.gets
    time.sleep(4)
    check('and never off', hub.said(t) == [UNSURE])
    check('and asked less often (%d in 4 s)' % (tv.gets - n), 3 <= tv.gets - n <= 6)
    tv.sleep()
    within('silent: off', hub.wait(OFF, 8), 5.5)
    tv.says = 'on'
    tv.start()
    within('a PowerState again: on', hub.wait(ON, 5), 2.6)
    t = time.time()
    tv.says = 'error'
    within('HTTP errors: there, power not known', hub.wait(UNSURE, 6), 3.2)
    tv.says = 'on'
    hub.wait(ON, 5)
    tv.says = 'hang'
    within('connections without an answer: the same', hub.wait(UNSURE, 8), 4)
    tv.says = 'on'
    hub.wait(ON, 5)
    check('and none of it was off', OFF not in hub.said(t))

    # the Hub's own network is down: says nothing of the TV
    t = time.time()
    open(net_down, 'w').close()
    within('the Hub without a network: unknown, not available', hub.wait(UNKNOWN, 6), 3.2)
    check('and not off', hub.said(t)[-1] == UNKNOWN and OFF not in hub.said(t))
    os.unlink(net_down)
    hub.wait(ON, 5)

    # the Hub does not take a report: it gets it as soon as it does
    hub.next()
    hub.close()
    tv.says = 'standby'
    time.sleep(1.6)
    hub.open()
    within('a report the Hub did not take is sent again', hub.wait(OFF, 4), 1.4)
    check('nothing of all this opened the remote control connection', len(srv.conns) == conns)

    # power commands: reports after one come from a poll after it
    tv.says = 'on'
    hub.wait(ON, 5)
    t = hub.next()
    time.sleep(1.2)
    p.send('PowerOn', config=cfg)
    within('PowerOn while on: said again at once, not only at the next repeat', hub.wait(ON, 4), 0.7)
    t = hub.next()
    time.sleep(1.2)
    tv.sleep()
    s = time.time()
    p.send('PowerOn', config=cfg)
    hub.wait(OFF, 8)
    check('PowerOn to a TV that is gone: the old "on" is not said after it', hub.said(s) == [OFF])
    time.sleep(4)
    hub.next()
    p.send('PowerOn', config=cfg)
    time.sleep(1.8)   # its own question to the TV (1.5 s), then the wake packet
    tv.start()
    within('TV woken by PowerOn: on, seen by the fast polls', hub.wait(ON, 5), 0.9)
    time.sleep(1.2)
    n = tv.gets
    p.send('KEY_POWER', config=cfg)
    key(TV.next(4))
    time.sleep(1.5)
    check('after a power key the TV is asked often (%d in 1.5 s)' % (tv.gets - n), tv.gets - n >= 7)
    time.sleep(1.5)
    n = tv.gets
    time.sleep(2)
    check('for a while only (%d in 2 s)' % (tv.gets - n), tv.gets - n <= 6)

    # the Hub sent a power command past the plugin (infrared)
    def settle(want, says):
        """The TV says so, the Hub knows, and the next report is a whole interval away"""
        tv.says = says
        if hub.said(time.time() - 3)[-1:] != [want]:
            hub.wait(want, 6)
        time.sleep(3)   # also the fast polls and the report of the last event are over
        hub.next()
        return time.time()

    s = settle(OFF, 'standby')
    while TV.next(0.01):
        pass
    event(p, 'command_sent', dict(sent, power='on'))
    time.sleep(0.5)
    tv.says = 'on'
    within('infrared PowerOn, the TV comes on: said at once', hub.wait(ON, 5, t=s), 1.2)
    check('and no old "off" before it', hub.said(s) == [ON])
    s = settle(OFF, 'standby')
    n = tv.gets
    event(p, 'command_sent', dict(sent, power='on'))
    took = hub.wait(OFF, 6, t=s)
    check('the TV misses it: "off" is said again (%.1f s)' % (took or 99), took is not None and 0.7 <= took <= 1.8)
    time.sleep(max(0, s + 2.2 - time.time()))
    check('once', len(hub.since(s)) == 1)
    check('and the TV is asked often (%d in 2.2 s)' % (tv.gets - n), tv.gets - n >= 9)
    s = time.time()
    event(p, 'command_sent', dict(sent, power='on'))
    took = hub.wait(OFF, 6, t=s)
    check('sent again by the step: said again (%.1f s)' % (took or 99), took is not None and 0.7 <= took <= 1.8)
    check('the "command" in an event is not run', TV.next(0.3) is None)
    settle(OFF, 'standby')
    time.sleep(1.2)   # past the shortest time between two reports
    s = time.time()
    event(p, 'command_sent', dict(sent, command='PowerOff', power='off'))
    within('infrared PowerOff to a TV that is off: said again at once', hub.wait(OFF, 4, t=s), 0.7)
    s = settle(OFF, 'standby')
    event(p, 'command_sent', dict(sent, command='VolumeUp'))
    event(p, 'command_sent', dict(sent, device='9', power='on'))
    event(p, 'command_sent', dict(sent, device='9', linkedTo=['8'], power='on'))
    event(p, 'device_state', {'devices': [{'device': '1', 'power': 'on'}]})
    n = tv.gets
    time.sleep(1.8)
    check('no power command, another device, another event: nothing (%d polls in 1.8 s)' % (tv.gets - n),
          tv.gets - n <= 6 and not hub.since(s))
    s = settle(OFF, 'standby')
    event(p, 'command_sent', dict(sent, device='9', linkedTo=['8', '1'], power='on'))
    took = hub.wait(OFF, 6, t=s)
    check('a linked device was switched: the TV is asked too (%.1f s)' % (took or 99), took is not None and took <= 1.8)
    tv.sleep()
    time.sleep(3)
    hub.next()
    s = time.time()
    event(p, 'command_sent', dict(sent, power='on'))
    took = hub.wait(OFF, 6, t=s)
    check('a TV asleep that does not answer: "off" is said again too (%.1f s)' % (took or 99), took is not None and took <= 1.8)
    tv.start()
    tv.says = 'on'
    hub.wait(ON, 5)

    # several devices: the same TV twice, a TV by name, one never seen, one known from before, one whose
    # name is never found, an id twice (the Hub refuses a report that names a device twice)
    with open(os.path.join(p.data, 'mac-127.0.0.5'), 'w') as f:
        f.write('AA:BB:CC:00:11:55')
    n, t = tv.gets, time.time()
    hub_devices[:] = [device('1', '127.0.0.1'), device('2', '127.0.0.1'), device('3', 'tv.test'), device('4', '127.0.0.4'),
                      device('5', '127.0.0.5'), device('6', 'slow.test'), device('1', '127.0.0.3')]
    within('a second TV, by name: on', hub.wait(ON, 5, '3'), 3.5)
    check('two devices with the same TV: both on', hub.said(time.time() - 3, '2')[-1:] == [ON])
    tv3.says = 'standby'
    within('the second TV off', hub.wait(OFF, 5, '3'), 1.8)
    check('the first one still on', hub.said(time.time() - 1, '1') == [ON])
    within('a silent TV with a learned MAC: off', hub.wait(OFF, 6, '5', t), 6)
    time.sleep(3)
    check('a silent address where no TV was ever seen: unknown', hub.said(t, '4')[-1] == UNKNOWN and OFF not in hub.said(t, '4'))
    check('a name that is not found: unknown', hub.said(t, '6')[-1] == UNKNOWN and OFF not in hub.said(t, '6'))
    check('each device once, all in every report', [s['device'] for s in hub.all[-1][1]['states']] == ['1', '2', '3', '4', '5', '6'])
    n = tv.gets
    time.sleep(2)
    check('one poll for the TV of two devices (%d in 2 s)' % (tv.gets - n), tv.gets - n <= 6)

    # keys while other TVs hang: no connection, no answer, no name
    tv3.says = 'hang'
    tv4 = Host('127.0.0.4')
    tv4.sleep()
    p.send('Up', config=cfg)
    TV.next(4)
    late = 0
    for _ in range(25):
        s = time.time()
        p.send('Up', config=cfg)
        if key(TV.next(4)) != ('Click', 'KEY_UP'):
            late = 9
        late = max(late, time.time() - s)
        time.sleep(0.07)
    check('a TV that hangs does not delay a key (slowest %.0f ms)' % (late * 1000), late < 0.2)
    p.send('Down', 'press', config=cfg)
    got = [key(TV.next())]
    s = time.time()
    for _ in range(8):
        time.sleep(0.1)
        p.send('Down', 'repeat', config=cfg)
    got.append(TV.next(0.01))
    p.send('Down', 'release', config=cfg)
    got.append(key(TV.next()))
    check('nor a held key', got == [('Press', 'KEY_DOWN'), None, ('Release', 'KEY_DOWN')] and time.time() - s < 1.1)
    p.send('Down', 'press', config=cfg)
    got = [key(TV.next())]
    s = time.time()
    got.append(key(TV.next()))
    check('nor its release by the plugin', got == [('Press', 'KEY_DOWN'), ('Release', 'KEY_DOWN')] and 0.5 < time.time() - s < 0.9)

    # devices that go
    hub_devices[:] = [device('1', '127.0.0.1'), device('3', 'tv.test', stateSource='assumed')]
    check('a removed device is left out', wait_for(lambda: list(hub.all[-1][2]) == ['1'], 4))
    time.sleep(1)
    n = tv3.gets
    time.sleep(1.5)
    check('and its TV is no longer asked', tv3.gets == n)
    hub_devices[:] = []
    check('the last one gone: an empty report', wait_for(lambda: hub.all[-1][1]['states'] == [], 4))
    t, n = time.time(), tv.gets
    time.sleep(3.5)
    check('then nothing', not hub.since(t) and tv.gets == n)

    seqs = [r[1]['seq'] for r in hub.all]
    gaps = [b[0] - a[0] for a, b in zip(hub.all, hub.all[1:])]
    check('one session, seq always higher, reporter samsung-tv', seqs == sorted(set(seqs)) and len({r[1]['session'] for r in hub.all}) == 1
          and {r[1]['reporter'] for r in hub.all} == {'samsung-tv'})
    check('never two reports within a second (%.2f s)' % min(gaps), min(gaps) > 1.0)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)

# a Hub that says when its device list changed: read then, and seldom without a reason
hub_devices[:] = [device('1', '127.0.0.1')]
n = hub_asked
p = Plugin(BIN, WORK2, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path, 'TEST_NET_DOWN': net_down,
                                      'HARMONY_EVENTS': 'config_changed,command_sent'})
try:
    check('events: the list is read at the start', wait_for(lambda: hub_asked > n, 4))
    time.sleep(0.3)
    n = hub_asked
    hub_devices[:] = [device('1', '127.0.0.1'), device('2', '127.0.0.1')]
    event(p, 'config_changed', {'type': 'config_changed', 'files': ['activities']})
    time.sleep(1.2)
    check('events: not again for other files, nor at the old interval', hub_asked == n)
    event(p, 'config_changed', {'type': 'config_changed', 'files': ['activities', 'devices']})
    check('events: read when the devices changed', wait_for(lambda: hub_asked == n + 1, 0.5))
    check('events: and the new device is reported', hub.wait(ON, 4, '2') is not None)
finally:
    p.stop()
print('samsung-tv fake TV: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
