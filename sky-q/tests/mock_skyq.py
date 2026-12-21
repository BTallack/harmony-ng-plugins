#!/usr/bin/env python3
"""Mock Sky Q box (REST 9006 and remote 49160 on 127.0.0.1, other ports) and the Hub's side.
Usage: mock_skyq.py <plugin binary> <work dir>"""
import http.server, json, os, queue, signal, socket, subprocess, sys, threading, time

BIN, WORK = sys.argv[1], sys.argv[2]
REST, REMOTE, SILENT = 19006, 19160, 19007
HUB_API = 18089  # the plugin is built with -DHUB_API_PORT=18089
os.makedirs(WORK, exist_ok=True)
box = {'standby': True, 'dev1_rest': REST}


def inventory():
    """The Hub's device list: two sky-q devices reported by the plugin, one whose state the Hub
    assumes, one of another plugin"""
    dev = lambda i, src, plugin, rest: {
        'id': i, 'name': 'Box ' + i, 'type': 'plugin:' + plugin, 'stateSource': src, 'plugin': plugin,
        'config': {'host': '127.0.0.1', 'port': REMOTE, 'rest_port': rest},
        'commands': [{'id': 'c1', 'name': 'PowerOn', 'keyCode': 'PLUGIN:%s:PowerOn' % plugin}]}
    return {'devices': [dev('7', 'plugin', 'sky-q', REST), dev('dev1', 'plugin', 'sky-q', box['dev1_rest']),
                        dev('8', 'assumed', 'sky-q', REST), dev('9', 'plugin', 'roku-ecp', REST)],
            'activities': []}


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != '/api/inventory':
            self.send_error(404)
            return
        body = json.dumps(inventory(), indent=2).encode()  # with line breaks, as the Hub's
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass
keys = queue.Queue()
key_times = []
silent_conns = []
failures = []


def check(name, cond):
    print(('  PASS ' if cond else '  FAIL ') + name)
    if not cond:
        failures.append(name)


class Rest(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != '/as/system/information':
            self.send_error(404)
            return
        body = json.dumps({'deviceType': 'GATEWAYSTB', 'activeStandby': box['standby'],
                           'modelName': 'ES240', 'hardwareName': 'Mock'}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except OSError:
            pass  # the plugin stops reading once it has "activeStandby"

    def log_message(self, *a):
        pass


def recv_n(c, n):
    b = b''
    while len(b) < n:
        d = c.recv(n - len(b))
        if not d:
            raise OSError('closed')
        b += d
    return b


def send_frame(c, data):
    """As the box (one segment), or cut into single bytes when box['fragment'] is set"""
    if not box.get('fragment'):
        c.sendall(data)
        return
    for b in data:
        c.sendall(bytes([b]))
        time.sleep(0.002)


def remote_conn(c):
    """Handshake as a real box (Q370) does it: version (12, echoed 12), security types 01 01
    (answered 01), security result (4, answered 00), ServerInit (24 + name), then key-down and
    key-up frames (8 bytes each). box['refuse']: no security types (count 0)."""
    try:
        c.settimeout(3)
        send_frame(c, b'SKY 000.001\n')
        if recv_n(c, 12) != b'SKY 000.001\n':
            return
        if box.get('refuse'):
            send_frame(c, b'\x00')
            time.sleep(0.5)
            return
        send_frame(c, b'\x01\x01')
        if recv_n(c, 1) != b'\x01':
            return
        send_frame(c, b'\x00\x00\x00\x00')
        if recv_n(c, 1) != b'\x00':
            return
        send_frame(c, b'\x00' * 20 + (5).to_bytes(4, 'big') + b'SKY-Q')
        down, up = recv_n(c, 8), recv_n(c, 8)
        if down[:2] == b'\x04\x01' and up[:2] == b'\x04\x00' and down[2:] == up[2:]:
            keys.put((down[6] - 224) * 16 + down[7])
            key_times.append(time.time())
        else:
            keys.put(('bad frame', down.hex(), up.hex()))
    except OSError:
        pass
    finally:
        c.close()


def remote_server():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', REMOTE))
    s.listen(8)
    while True:
        c, _ = s.accept()
        threading.Thread(target=remote_conn, args=(c,), daemon=True).start()


def silent_server():
    """Accepts and never answers: a box that hangs (offline after the status timeout)"""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', SILENT))
    s.listen(8)
    while True:
        silent_conns.append(s.accept()[0])


def key(timeout=2.0):
    try:
        return keys.get(timeout=timeout)
    except queue.Empty:
        return None


http.server.ThreadingHTTPServer.allow_reuse_address = True
rest = http.server.ThreadingHTTPServer(('127.0.0.1', REST), Rest)
threading.Thread(target=rest.serve_forever, daemon=True).start()
hubapi = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_API), HubApi)
threading.Thread(target=hubapi.serve_forever, daemon=True).start()
threading.Thread(target=remote_server, daemon=True).start()
threading.Thread(target=silent_server, daemon=True).start()

# The Hub's socket: replies and state datagrams
hub_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_path):
    os.unlink(hub_path)
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)
hub.settimeout(0.1)


def hub_msgs():
    out = []
    while True:
        try:
            out.append(json.loads(hub.recv(4096)))
        except socket.timeout:
            return out


sock = os.path.join(WORK, 'sky-q.sock')
log = open(os.path.join(WORK, 'plugin.log'), 'w')
env = dict(os.environ, HARMONY_HUB_SOCKET=hub_path, HARMONY_PLUGIN_DATA=os.path.join(WORK, 'data'))
proc = subprocess.Popen([BIN, sock], env=env, stdout=log, stderr=subprocess.STDOUT)
for _ in range(100):
    if os.path.exists(sock):
        break
    time.sleep(0.05)
cfg = {'host': '127.0.0.1', 'port': REMOTE, 'rest_port': REST}


def send(command, action='tap', rid='', **over):
    msg = {'plugin_id': 'sky-q', 'device_id': 'dev1', 'command': command, 'action': action,
           'ts': int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000), 'config': dict(cfg, **over)}
    if rid:
        msg['id'] = rid
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps(msg).encode(), sock)
    s.close()


try:
    # From the Hub's device list, before any command: the devices whose state the plugin reports
    box['standby'] = True
    seen = {}
    t_end = time.time() + 5
    while time.time() < t_end and not ('7' in seen and 'dev1' in seen):
        for x in hub_msgs():
            for st in x.get('states', []):
                seen[st['device']] = st['power']
    check('state from the Hub list before any command: %s' % seen,
          seen.get('7') == 'off' and seen.get('dev1') == 'off' and '8' not in seen and '9' not in seen)

    send('PowerOn')
    check('PowerOn in standby (activeStandby true) -> power key 0', key() == 0)
    box['standby'] = False
    send('PowerOn')
    check('PowerOn when on (activeStandby false) -> nothing', key(1.0) is None)
    send('PowerOff')
    check('PowerOff when on -> power key 0', key() == 0)
    box['standby'] = True
    send('PowerOff')
    check('PowerOff in standby -> nothing', key(1.0) is None)
    send('PowerToggle')
    check('PowerToggle -> power key 0 always', key() == 0)

    send('DirectionUp')
    check('DirectionUp -> key 16', key() == 16)
    for a in ('press', 'repeat', 'repeat', 'release'):
        send('Right', a)
    check('held Right -> press and each repeat (3x 19)', [key() for _ in range(3)] == [19] * 3 and key(0.5) is None)
    for a in ('press', 'repeat', 'release'):
        send('Home', a)
    check('held Home -> once (11)', key() == 11 and key(0.5) is None)
    got = []
    for c, want in (('sky', 241), ('tvguide', 11), ('i', 14), ('backup', 2), ('dismiss', 2), ('5', 53),
                    ('Red', 32), ('Blue', 35), ('record', 67), ('ff', 69), ('rw', 71), ('pause', 65),
                    ('ChannelDown', 7), ('select', 1)):
        send(c)
        got.append((c, key(), want))
    check('key codes ' + ', '.join('%s=%s' % (c, k) for c, k, _ in got), all(k == w for _, k, w in got))

    time.sleep(2.2)
    hub_msgs()
    send('Status', rid='r1')
    time.sleep(2.5)
    m = hub_msgs()
    check('Status in standby -> reply "off"', any(x.get('id') == 'r1' and x.get('reason') == 'off' for x in m))
    box['standby'] = False
    send('Status', rid='r2')
    time.sleep(2.5)
    m = hub_msgs()
    check('Status when on -> reply "on" and state datagram power on',
          any(x.get('id') == 'r2' and x.get('reason') == 'on' for x in m) and
          any(s.get('power') == 'on' for x in m for s in x.get('states', [])))

    t0 = time.time()
    send('PowerOn', rid='r3', rest_port=SILENT)
    time.sleep(3.0)
    m = hub_msgs()
    check('offline (status port hangs) -> nothing sent, reply "offline" after the timeout',
          key(0.5) is None and any(x.get('id') == 'r3' and x.get('reason') == 'offline' and not x.get('ok') for x in m))
    check('offline -> state datagram power unknown, available false',
          any(s.get('power') == 'unknown' and s.get('available') is False for x in m for s in x.get('states', [])))
    send('PowerOff', rest_port=REST + 50)  # nothing listening: refused at once
    check('offline (port closed) -> nothing sent', key(1.0) is None)

    box['standby'] = True
    send('Status')
    time.sleep(3.0)
    hub_msgs()
    t0 = time.time()
    beats = []
    while time.time() - t0 < 28:
        beats += [x for x in hub_msgs() if 'states' in x]
    seqs = [x['seq'] for x in beats]
    check('heartbeat: unchanged state reported again within 28 s (%d reports), seq rising' % len(beats),
          beats and seqs == sorted(set(seqs)) and all(x['reporter'] == 'sky-q' for x in beats))
    check('reports at most one per second', all(b - a >= 0 for a, b in zip(seqs, seqs[1:])) and len(beats) <= 28)

    # Frames cut into single bytes on the way: read by their lengths, the key still arrives
    box['fragment'] = True
    send('Green')
    check('handshake frames cut into single bytes -> key 33 arrives', key(4.0) == 33)
    box['fragment'] = False
    box['refuse'] = True
    send('Green')
    check('box offers no security type -> no key sent', key(1.5) is None)
    box['refuse'] = False

    # The pairing Check: status port and the remote handshake, no key
    status_path = '/tmp/plugins/sky-q.status'
    for pair_port, want_ok in ((REMOTE, True), (REST + 77, False)):
        try:
            os.unlink(status_path)
        except OSError:
            pass
        send('pair', 'start_pair', host='127.0.0.1', port=pair_port, rest_port=REST)
        st = None
        for _ in range(40):
            try:
                st = json.load(open(status_path))
                break
            except (OSError, ValueError):
                time.sleep(0.1)
        check('Check with remote port %s -> ok %s (%s), no key' % (pair_port, want_ok, st and st.get('message')),
              st is not None and st.get('ok') is want_ok and key(0.5) is None)

    # A box whose status port hangs: the background check (every 10 s) must give way to keys
    box['dev1_rest'] = SILENT  # the Hub's list says the same as the commands
    send('Status', rest_port=SILENT)
    time.sleep(2.0)
    while not keys.empty():
        keys.get()
    sent, lat = [], []
    hung_before = len(silent_conns)
    t_end = time.time() + 12
    while time.time() < t_end:
        n0 = len(key_times)
        t0 = time.time()
        send('Up', rest_port=SILENT)
        k = key(2.0)
        if k == 16 and len(key_times) > n0:
            lat.append(key_times[-1] - t0)
        time.sleep(0.2)
    hung = len(silent_conns) - hung_before
    check('keys while the status port hangs: %d keys, slowest %.2f s (< 0.6 s), %d background checks hung meanwhile'
          % (len(lat), max(lat or [9]), hung), len(lat) >= 20 and max(lat) < 0.6 and hung >= 1)

    hub_msgs()
    send('PowerToggle', rest_port=SILENT)
    check('PowerToggle on an offline box -> power key 0', key() == 0)
    time.sleep(2.5)
    m = hub_msgs()
    check('PowerToggle on an offline box leaves its state unknown (no "on")',
          not any(s.get('power') == 'on' for x in m for s in x.get('states', [])))

    # Ports out of range fall back to the defaults (49160 / 9006, nothing listens there here)
    send('Up', port=70000)
    check('remote port 70000 -> not used (nothing at the mock)', key(1.0) is None)
    send('Status', rid='r9', rest_port=-1)
    time.sleep(2.5)
    check('status port -1 -> not used, answer "offline"',
          any(x.get('id') == 'r9' and x.get('reason') == 'offline' for x in hub_msgs()))
    send('Up')
    check('plugin still answers after bad ports', key() == 16)

    # A device of a command that is not in the Hub's list: nothing reported for it
    hub_msgs()
    msg = {'plugin_id': 'sky-q', 'device_id': 'unlisted', 'command': 'Status', 'action': 'tap',
           'ts': int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000), 'config': cfg}
    s0 = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s0.sendto(json.dumps(msg).encode(), sock)
    s0.close()
    time.sleep(2.5)
    check('device not in the Hub list -> never reported',
          not any(st['device'] == 'unlisted' for x in hub_msgs() for st in x.get('states', [])))

    # SIGTERM in the middle of a status wait on the hanging port
    send('Status', rest_port=SILENT)
    time.sleep(0.3)
    t0 = time.time()
    proc.send_signal(signal.SIGTERM)
    try:
        rc = proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = -1
    dt = time.time() - t0
    check('SIGTERM during a network wait -> exit 0 in %.2f s (< 1 s)' % dt, rc == 0 and dt < 1.0)
finally:
    if proc.poll() is None:
        proc.kill()
    log.close()
print('sky-q: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
if failures:
    print(open(os.path.join(WORK, 'plugin.log')).read())
sys.exit(1 if failures else 0)
