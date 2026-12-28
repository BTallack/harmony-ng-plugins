#!/usr/bin/env python3
"""roon against a fake Roon Server and a fake Hub (its device list on 127.0.0.1:18090 and its report
socket). The plugin is built with -DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000
-DRETRY_MS=500 -DJOB_TTL_MS=2500 -DANSWER_MS=1500 -DQUIET_MS=2500 -DPAIR_MS=4000, and with a name lookup
that hangs (scripts/slow_resolve.h).
Usage: test_fake_roon.py <bin> <work>"""
import base64, http.server, json, os, shutil, socket, stat, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402

BIN = os.path.abspath(sys.argv[1])
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])  # a socket path has room for 107 bytes: relative ones always fit
shutil.rmtree('p', ignore_errors=True)
HUB_PORT, ROON_PORT, TOKEN = 18090, 19330, 'tok"en-SECRET\\1'


def zone(zid, name, outputs=None, state='paused', title='Teardrop', artist='Massive Attack', album='Mezzanine', length=330, pos=10, **more):
    # the outputs first: they have the same names inside
    return {'outputs': [{'output_id': o, 'display_name': n, 'zone_id': zid, 'state': 'decoy',
                         'volume': {'type': 'db', 'min': -80, 'max': 0, 'value': -40}} for o, n in (outputs or [('o-' + zid, name)])],
            'zone_id': zid, 'display_name': name, 'state': state,
            'is_pause_allowed': True, 'is_seek_allowed': True, 'queue_items_remaining': 3,
            'settings': {'loop': 'disabled', 'shuffle': False, 'auto_radio': True},
            'now_playing': {'one_line': {'line1': 'decoy'}, 'two_line': {'line1': 'decoy'}, 'length': length, 'seek_position': pos,
                            'three_line': {'line1': title, 'line2': artist, 'line3': album}}, **more}


ACTIONS = ['Play Now', 'Add Next', 'Queue', 'Start Radio']
ALBUMS = [('Kind of Blue', '[[17|Miles Davis]] & [[18|John "Trane" Coltrane]]')] + [('Album %d' % i, 'Artist %d' % i) for i in range(1, 60)]
COVER = open(os.path.dirname(os.path.abspath(__file__)) + '/test_cover.jpg', 'rb').read()


class Browse:
    """Roon's lists: a stack of levels for each hierarchy and session"""
    def __init__(self, roon):
        self.roon, self.stacks, self.calls, self.loads, self.pad = roon, {}, [], [], 0

    def root(self, h):
        if h == 'albums':
            return ('Albums', None, [(t, s, 'list') for t, s in ALBUMS])
        if h == 'internet_radio':
            return ('My Live Radio', None, [('Groove Salad', 'SomaFM', 'action_list'), ('Broken', '', 'action')])
        if h == 'genres':
            return ('Genres', None, [('Largest', None, 'header'), ('Smaller', None, 'header'), ('Jazz ' * 40, 'x' * 300, 'list')] + [('\u0416' * 90, '\u0416' * 90, 'list')] * 48)
        if h == 'artists' and self.pad:
            return ('Artists', None, [('a' * max(1, min(72, self.pad)), 'b' * max(0, self.pad - 72), 'list')] + [('c' * 72, None, 'list')] * 49)
        return (h.title(), None, [])

    def browse(self, b):
        self.calls.append(b)
        k = (b['multi_session_key'], b['hierarchy'])
        if b.get('pop_all') or k not in self.stacks:
            self.stacks[k] = [self.root(b['hierarchy'])]
        st = self.stacks[k]
        if b.get('pop_levels'):
            del st[max(1, len(st) - b['pop_levels']):]
        if 'item_key' in b:
            level, i = map(int, b['item_key'].split(':'))
            if level != len(st) - 1 or i >= len(st[-1][2]):
                return 'InvalidItemKey', {}
            title, sub, hint = st[-1][2][i]
            if title == 'Broken':
                return 'Success', {'action': 'message', 'message': 'Station [[5|X]] is off', 'is_error': True}
            if hint == 'action':
                z = self.roon.find(b['zone_or_output_id'])
                if title in ('Play Now', 'Start Radio'):
                    z['state'] = 'playing'
                    self.roon.changed(zones_changed=[z])
                return 'Success', {'action': 'none'}
            if hint == 'action_list':
                st.append((title, None, [(a, None, 'action') for a in ACTIONS], 'action_list'))
            else:
                st.append((title, sub, [('Play Album', None, 'action_list'), ('Search', None, 'list')] + [('%d. Track' % n, None, 'action_list') for n in range(1, 6)]))
        return 'Success', {'action': 'list', 'list': self.list(st)}

    def list(self, st):
        t = st[-1]
        return {'title': t[0], 'subtitle': t[1], 'count': len(t[2]), 'level': len(st) - 1, 'image_key': None, 'display_offset': None, 'hint': t[3] if len(t) > 3 else None}

    def load(self, b):
        self.loads.append(b)
        st = self.stacks[(b['multi_session_key'], b['hierarchy'])]
        at = b['offset']
        items = [{'title': t, 'subtitle': s, 'image_key': None, 'item_key': None if t == 'Largest' else '%d:%d' % (len(st) - 1, i), 'hint': h,
                  **({'input_prompt': {'prompt': 'Search', 'action': 'Go', 'value': None}} if t == 'Search' else {})}
                 for i, (t, s, h) in enumerate(st[-1][2])][at:at + b['count']]
        return 'Success', {'items': items, 'offset': at, 'list': self.list(st)}


class Roon:
    def __init__(self):
        self.lists, self.images, self.deaf, self.wakes, self.refuse = Browse(self), [], set(), False, set()
        self.cover = COVER
        self.zones = {z['zone_id']: z for z in (zone('z1', 'Living Room'), zone('z2', 'Küche "2"', title='Früh, "am" Morgen'))}
        self.enabled, self.seek_delay, self.mute, self.slow_state = False, 0, False, False
        self.regs, self.calls, self.answers, self.paths = [], [], [], []
        self.srv = FakeWsServer(ROON_PORT, '.', tls=False, on_open=lambda c: self.paths.append(c.path), on_binary=self.on)

    def send(self, c, first, rid, body=None, content='application/json'):
        b = b'' if body is None else json.dumps(body, ensure_ascii=False, separators=(',', ':')).encode()
        h = 'MOO/1 %s\nRequest-Id: %s\n' % (first, rid)
        if body is not None:
            h += 'Content-Length: %d\nContent-Type: %s\n' % (len(b), content)
        try:
            c._frame(2, h.encode() + b'\n' + b)
        except OSError:
            c.closed = True

    def let_in(self, c):
        self.send(c, 'CONTINUE Registered', c.reg, {'core_id': 'core/1', 'display_name': 'Attic', 'display_version': '2.0', 'token': TOKEN,
                                                    'provided_services': ['com.roonlabs.transport:2'], 'http_port': 9330})

    def find(self, zid):
        return next((z for z in self.zones.values() if zid in [o['output_id'] for o in z['outputs']] + [z['zone_id']]), None)

    def enable(self):
        self.enabled = True
        for c in self.srv.open_conns():
            if getattr(c, 'reg', None) and not getattr(c, 'sub', None):
                self.let_in(c)

    def changed(self, **body):
        for c in self.srv.open_conns():
            if getattr(c, 'sub', None):
                self.send(c, 'CONTINUE Changed', c.sub, body)

    def set(self, zid, **more):
        self.zones[zid].update(more)
        self.changed(zones_changed=[self.zones[zid]])

    def on(self, c, data):
        head, body = data.split(b'\n\n', 1)
        lines = head.decode().split('\n')
        h = dict(x.split(': ', 1) for x in lines[1:])
        assert len(body) == int(h.get('Content-Length', 0)), data
        body = json.loads(body) if body else None
        rid, (verb, name) = h['Request-Id'], lines[0].split(' ', 2)[1:]
        if verb != 'REQUEST':
            self.answers.append((verb, name, rid))
            return
        if self.mute:
            return
        if name.endswith('registry:1/info'):
            return self.send(c, 'COMPLETE Success', rid, {'core_id': 'core/1', 'display_name': 'Attic', 'display_version': '2.0'})
        if name.endswith('registry:1/register'):
            self.regs.append(body)
            c.reg = rid
            if self.enabled or body.get('token') == TOKEN:
                self.let_in(c)
            return
        svc, call = name.split('/')
        if call in self.deaf:
            self.calls.append((time.time(), call, body))
            return
        if call in self.refuse:
            return self.send(c, 'COMPLETE NotAllowed', rid)
        if svc == 'com.roonlabs.browse:1':
            word, b = getattr(self.lists, call)(body)
            return self.send(c, 'COMPLETE ' + word, rid, b)
        if svc == 'com.roonlabs.image:1':
            self.images.append(body)
            if self.cover is None:
                return
            if body['image_key'] == 'none':
                return self.send(c, 'COMPLETE NotFound', rid)
            head = 'MOO/1 COMPLETE Success\nRequest-Id: %s\nContent-Length: %d\nContent-Type: image/jpeg\n\n' % (rid, len(self.cover))
            return c._frame(2, head.encode() + self.cover)
        if call == 'transfer_zone':
            self.calls.append((time.time(), call, body))
            a, b = self.find(body['from_zone_or_output_id']), self.find(body['to_zone_or_output_id'])
            b.update(state='playing' if self.wakes or a['state'] == 'playing' else 'paused', now_playing=a['now_playing'])
            a.update(state='stopped', now_playing=None)
            self.send(c, 'COMPLETE Success', rid)
            return self.changed(zones_changed=[a, b])
        assert svc == 'com.roonlabs.transport:2', name
        self.calls.append((time.time(), call, body))
        if call == 'subscribe_zones':
            c.sub = rid
            return self.send(c, 'CONTINUE Subscribed', rid, {'zones': list(self.zones.values())})
        if call == 'get_zones':
            return self.send(c, 'COMPLETE Success', rid, {'zones': list(self.zones.values())})
        z = next((z for z in self.zones.values() if body['zone_or_output_id'] in [o['output_id'] for o in z['outputs']] + [z['zone_id']]), None)
        if not z:
            return self.send(c, 'COMPLETE ZoneNotFound', rid)
        what = body.get('control')
        if call == 'seek':
            time.sleep(self.seek_delay)
        self.send(c, 'COMPLETE Success', rid)
        if self.slow_state:
            return
        if call == 'change_settings':
            z['settings'].update({k: v for k, v in body.items() if k != 'zone_or_output_id'})
        if what:
            now = z['state']
            z['state'] = {'play': 'playing', 'pause': 'paused', 'stop': 'stopped',
                          'playpause': 'paused' if now == 'playing' else 'playing'}.get(what, now)
        self.changed(zones_changed=[z])

    def got(self, call=None):
        return [b for _, n, b in self.calls if n not in ('subscribe_zones', 'get_zones') and call in (None, n)]

    def controls(self):
        return [(b['zone_or_output_id'], b['control']) for b in self.got('control')]


class Hub:
    def __init__(self):
        self.devices, self.caps = [], ['device_state', 'device_state_media']
        self.activity, self.activities, self.asked, self.broken = '-1', [], [], None
        hub = self

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                hub.asked.append((time.time(), self.path))
                b = json.dumps({'devices': hub.devices} if 'inventory' in self.path else {'activities': hub.activities, 'currentId': hub.activity} if self.path == '/api/activities'
                               else {'activity': hub.activity, 'state': 2} if self.path == '/api/activity' else {'capabilities': hub.caps}, indent=1).encode()
                self.send_response(500 if self.path == hub.broken else 200)
                self.end_headers()
                self.wfile.write(b)

            def log_message(self, *a):
                pass
        self.http = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), H)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        self.reports, self.replies = [], {}
        if os.path.exists('hub.sock'):
            os.unlink('hub.sock')
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.s.bind('hub.sock')
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while True:
            m = json.loads(self.s.recv(8192))
            if 'states' in m:
                self.reports.append((time.time(), m))
            else:
                self.replies[m['id']] = m

    def device(self, did, zone, host='127.0.0.1', **more):
        return {'id': did, 'name': 'x', 'plugin': 'roon', 'stateSource': 'plugin', 'commands': [{'name': 'zone'}],
                'config': {'host': host, 'port': ROON_PORT, 'zone': zone, **more}}

    def state(self, did):
        return next((x for x in self.reports[-1][1]['states'] if x['device'] == did), None) if self.reports else None

    def shows(self, did, timeout=4, **want):
        ok = wait_for(lambda: (s := self.state(did)) and all(s.get(k) == v for k, v in want.items()), timeout)
        if not ok:
            print('     ', self.state(did))
        return bool(ok)


roon, hub = Roon(), Hub()
hub.devices = [hub.device('7', 'living room'), hub.device('8', 'Küche "2"'), {'id': '9', 'plugin': 'other', 'config': {'host': 'x', 'zone': 'y'}}]
n_id = 0


def start():
    return Plugin(BIN, 'p', 'roon', {'HARMONY_HUB_SOCKET': 'hub.sock'})


p = start()


def send(cmd, action='tap', zone='Living Room', reply=True, **more):
    """Sends a command and returns the plugin's answer"""
    global n_id
    n_id += 1
    cfg = {'host': '127.0.0.1', 'port': ROON_PORT, 'zone': zone, **more}
    p.send(cmd, action, id='c%d' % n_id, **{k: v for k, v in cfg.items() if v is not None})
    return wait_for(lambda: hub.replies.get('c%d' % n_id), 2) if reply else None


def pair():
    p.clear_status()
    p.send('', 'start_pair')


def after(fn, wait=.4):
    n = len(roon.got())
    fn()
    time.sleep(wait)
    return roon.got()[n:]


print('Registration')
check('it registers', wait_for(lambda: roon.regs, 4))
r = roon.regs[0]
check('on the path /api', roon.paths[0] == '/api')
check('with what Roon requires', all(isinstance(r[k], str) and r[k] for k in ('extension_id', 'display_name', 'display_version', 'publisher', 'email')))
check('named by its address, so that two Hubs can be told apart', r['display_name'] == 'Harmony Hub (127.0.0.1)')
check('for the transport service, and lists and covers when Roon has them', r['required_services'] == ['com.roonlabs.transport:2'] and r['optional_services'] == ['com.roonlabs.browse:1', 'com.roonlabs.image:1'] and 'com.roonlabs.ping:1' in r['provided_services'])
check('with no token the first time', 'token' not in r)
check('the Hub hears that the zone is not there', hub.shows('7', available=False, power='unknown', playing=None, title=None))
time.sleep(1)
a = send('Play')
check('a key before Enable is refused with the reason', not a['ok'] and 'Extensions' in a['reason'])
pair()
check('Connect waits', p.status(1) is None)
check('and says what to do when nobody presses Enable', 'press Enable' in (p.status(5) or {}).get('message', ''))
check('it stays on one connection meanwhile, so that Enable counts', len(roon.srv.conns) == 1 and len(roon.regs) == 1)
pair()
time.sleep(.5)
roon.enable()
s = p.status(3)
check('Enable while Connect waits: done', s and s['ok'] and s['stage'] == 'done' and 'Attic' in s['message'])
check('no key from before comes out late', roon.got() == [])
token_file = 'p/data/token-core-1'
check('the token is kept, for the owner only', os.path.exists(token_file) and stat.S_IMODE(os.stat(token_file).st_mode) == 0o600)

PART = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PART', '')  # keys or app; both without it
if PART in ('', 'keys'):
    print('State')
    check('state, title, artist, album and time', hub.shows('7', available=True, power='on', playing='paused', title='Teardrop', artist='Massive Attack',
                                                          album='Mezzanine', elapsed=10, duration=330))
    check('no volume is reported', hub.state('7')['volume'] is None and hub.state('7')['muted'] is None)
    check('a name and a title with quotes and umlauts', hub.shows('8', title='Früh, "am" Morgen'))
    check('a device of another plugin is not reported', hub.state('9') is None)
    roon.set('z1', state='playing')
    check('playing', hub.shows('7', playing='playing'))
    t = time.time()
    check('the time runs on by itself', wait_for(lambda: 12 <= hub.state('7')['elapsed'] <= 11 + time.time() - t, 6))
    def next_report():
        n = len(hub.reports)
        wait_for(lambda: len(hub.reports) > n, 4)
        return hub.reports[-1][0]


    t0, e0 = next_report(), hub.state('7')['elapsed']
    n = len(hub.reports)
    while len(hub.reports) == n and time.time() < t0 + 4:
        roon.changed(zones_seek_changed=[{'zone_id': 'z1', 'seek_position': e0 + int(time.time() - t0), 'queue_time_remaining': 9}])
        time.sleep(.3)
    check('the seconds that go by are no news', hub.reports[-1][0] - t0 > 2.7)
    roon.changed(zones_seek_changed=[{'zone_id': 'z1', 'seek_position': 200, 'queue_time_remaining': 9}])
    check('a jump is', wait_for(lambda: 200 <= (hub.state('7')['elapsed'] or 0) <= 203, 2.5))
    roon.set('z1', state='loading')
    time.sleep(2.2)
    check('between two tracks it still plays', hub.state('7')['playing'] == 'playing')
    roon.set('z1', state='stopped', now_playing=None)
    check('stopped: idle, and no title', hub.shows('7', playing='idle', title=None, artist=None, elapsed=None, duration=None))
    roon.set('z1', **zone('z1', 'Living Room', state='playing', title='Radio X', length=None, pos=None, is_pause_allowed=False, is_seek_allowed=False))
    check('live radio has a title and no time', hub.shows('7', playing='playing', title='Radio X', elapsed=None, duration=None))
    gaps = [b[0] - a[0] for a, b in zip(hub.reports, hub.reports[1:])]
    check('never two reports within a second', min(gaps) > 1)

    print('Commands')
    check('Pause stops live radio, which cannot pause', after(lambda: send('Pause')) == [{'zone_or_output_id': 'o-z1', 'control': 'stop'}])
    a = []
    check('no seek in live radio', after(lambda: a.append(send('SeekForward'))) == [] and not a[0]['ok'])
    roon.set('z1', **zone('z1', 'Living Room'))
    time.sleep(.2)
    for cmd, want in (('Play', 'play'), ('Pause', 'pause'), ('PlayPause', 'playpause'), ('Next', 'next'), ('Previous', 'previous'), ('Stop', 'stop'),
                      ('FastForward', 'next'), ('Rewind', 'previous')):
        a = []
        check(cmd, after(lambda: a.append(send(cmd)), .2) == [{'zone_or_output_id': 'o-z1', 'control': want}] and a[0]['ok'])
    check('to the other zone', after(lambda: send('Play', zone='Küche "2"')) == [{'zone_or_output_id': 'o-z2', 'control': 'play'}])
    check('in small letters too, a name the plugin meets for the first time', after(lambda: send('Pause', zone='küche "2"')) == [{'zone_or_output_id': 'o-z2', 'control': 'pause'}])
    check('by the output\'s id', after(lambda: send('Pause', zone='o-z2')) == [{'zone_or_output_id': 'o-z2', 'control': 'pause'}])
    check('a held key acts once', len(after(lambda: [send('Next', x) for x in ('press', 'repeat', 'repeat', 'release')])) == 1)
    check('seek steps', after(lambda: send('SeekForward', seek_step=30)) == [{'zone_or_output_id': 'o-z1', 'how': 'relative', 'seconds': 30}])
    check('back by default 10', [b['seconds'] for b in after(lambda: send('SeekBack'))] == [-10])
    roon.seek_delay = .6
    got = after(lambda: [send('SeekForward', x) for x in ['press'] + ['repeat'] * 5 + ['release']], 1.6)
    roon.seek_delay = 0
    check('held: one seek on its way at a time, none lost', sum(b['seconds'] for b in got) == 60 and len(got) <= 3)
    got = after(lambda: [send('FastForward', x) for x in ('press', 'repeat', 'repeat', 'release')])
    check('held FastForward seeks and does not skip', got and all('seconds' in b for b in got) and sum(b['seconds'] for b in got) == 20)
    got = after(lambda: [send('Rewind', x) for x in ('press', 'release')])
    check('pressed and released: the track before', [b.get('control') for b in got] == ['previous'])
    got = after(lambda: (send('ShuffleToggle'), send('ShuffleToggle')))
    check('shuffle on and off again', [b['shuffle'] for b in got] == [True, False])
    roon.slow_state = True
    got = after(lambda: (send('ShuffleToggle'), time.sleep(.2), send('ShuffleToggle')))
    check('also when Roon is slow to say so', [b['shuffle'] for b in got] == [True, False])
    roon.slow_state = False
    roon.set('z1')
    check('Roon Radio from on to off', [b['auto_radio'] for b in after(lambda: send('RadioToggle'))] == [False])
    check('repeat goes to the next kind', [b['loop'] for b in after(lambda: send('RepeatToggle'))] == ['next'])
    roon.set('z1', state='playing')
    time.sleep(.2)
    check('PowerOff pauses what plays', [b['control'] for b in after(lambda: send('PowerOff'))] == ['pause'])
    time.sleep(.2)
    check('and leaves alone what does not', after(lambda: send('PowerOff')) == [])
    roon.slow_state = True
    check('PowerOff right after Play pauses, though Roon has not said yet that it plays',
          [b['control'] for b in after(lambda: (send('Play'), time.sleep(.2), send('PowerOff')))] == ['play', 'pause'])
    check('Play and Pause at once: the Play does not go out late', [b['control'] for b in after(lambda: (os.kill(p.proc.pid, 19), send('Play', reply=False),
          send('Pause', reply=False), os.kill(p.proc.pid, 18)))] == ['pause'])
    roon.slow_state = False
    for cmd in ('VolumeUp', 'VolumeDown', 'SetVolume', 'MuteToggle', 'Nonsense'):
        a = []
        check('%s is refused and sends nothing' % cmd, after(lambda: a.append(send(cmd)), .1) == [] and not a[0]['ok'])
    check('no zone in the settings: refused', not send('Play', zone='')['ok'] and not send('Play', host=None)['ok'])
    a = send('Play', zone='Nowhere')
    time.sleep(.3)
    b = send('Play', zone='Nowhere')
    check('a zone Roon does not have: refused', not b['ok'] and 'no such zone' in b['reason'])
    check('no volume call was ever made', {n for _, n, _ in roon.calls} <= {'subscribe_zones', 'get_zones', 'control', 'seek', 'change_settings'})

    print('Zones that come, go and are grouped')
    z1 = roon.zones.pop('z1')
    roon.changed(zones_removed=['z1'])
    check('gone: not available', hub.shows('7', available=False))
    check('and a key is refused', not send('Play')['ok'])
    roon.zones['z5'] = zone('z5', 'Living Room', outputs=[('o-z1', 'Living Room')])
    roon.changed(zones_added=[roon.zones['z5']])
    check('back under another zone id', hub.shows('7', available=True))
    del roon.zones['z5']
    roon.zones['z2'] = zone('z2', 'Küche "2" + 1', outputs=[('o-z2', 'Küche "2"'), ('o-z1', 'Living Room')], title='Together')
    roon.changed(zones_changed=[roon.zones['z2']], zones_removed=['z5'])
    check('grouped: both show what the group plays', hub.shows('7', title='Together') and hub.shows('8', title='Together'))
    check('and commands still go to the output', after(lambda: send('Play')) == [{'zone_or_output_id': 'o-z1', 'control': 'play'}])
    roon.zones['z6'] = zone('z6', 'Living Room', outputs=[('o-z1', 'Living Room')], title='Alone')
    roon.zones['z2'] = zone('z2', 'Küche "2"')
    roon.changed(zones_added=[roon.zones['z6']], zones_changed=[roon.zones['z2']])
    check('ungrouped in one message', hub.shows('7', title='Alone', available=True) and hub.shows('8', title='Teardrop', available=True))
    roon.zones['z7'] = zone('z7', 'Garden', title='Birds')
    hub.devices.append(hub.device('11', 'Garden'))
    check('a new device\'s zone is read', hub.shows('11', 5, title='Birds'))

    print('Connection')
    for c in roon.srv.open_conns():
        roon.send(c, 'REQUEST com.roonlabs.ping:1/ping', 77)
        roon.send(c, 'REQUEST com.roonlabs.other:1/x', 78, {})
        roon.send(c, 'CONTINUE Changed', c.sub, {})
        c._frame(2, b'nonsense\n\n')
        c._frame(2, b'MOO/1 COMPLETE Success\n\n')
    time.sleep(.3)
    check('Roon\'s ping is answered, a request it does not know refused', ('COMPLETE', 'Success', '77') in roon.answers and ('COMPLETE', 'InvalidRequest', '78') in roon.answers)
    conns = len(roon.srv.conns)
    time.sleep(4)
    check('a quiet connection stays', len(roon.srv.conns) == conns)
    roon.enabled = False
    next_report()
    time.sleep(2.2)  # so that a report could go out at once
    n, m = len(roon.regs), len(hub.reports)
    roon.mute = True
    roon.srv.open_conns()[0].close()
    time.sleep(1)
    roon.mute = False
    check('closed: connected again, let in by the token', wait_for(lambda: len(roon.regs) > n, 4) and roon.regs[-1].get('token') == TOKEN)
    check('as the same extension', roon.regs[-1]['extension_id'] == r['extension_id'])
    time.sleep(1)
    check('a short outage is not told', len(hub.reports) > m and all(x['available'] for _, rep in hub.reports[m:] for x in rep['states']))
    roon.changed()  # a sign of life: from here on, quiet for longer than FRESH_MS and less than QUIET_MS
    time.sleep(2.15)
    roon.srv.answer_pings = False
    n = len(roon.srv.conns)
    got = after(lambda: send('Next'), 3)
    roon.srv.answer_pings = True
    check('a dead connection is noticed before the key goes out', len(roon.srv.conns) > n)
    check('and the key comes through once', [b['control'] for b in got] == ['next'])
    roon.srv.answer_pings = False
    n = len(roon.srv.conns)
    check('and without a key, by a ping', wait_for(lambda: len(roon.srv.conns) > n, 6))
    roon.srv.answer_pings = True
    roon.mute = True
    for c in roon.srv.open_conns():
        c.close()
    check('a long outage is told', hub.shows('7', 8, available=False))
    n_got = len(roon.got())
    got = after(lambda: (send('Play'), send('Next')), 3)
    roon.mute = False
    check('it comes back', hub.shows('7', 8, available=True))
    time.sleep(.5)
    check('and the keys of the outage were dropped, no burst', got == [] and len(roon.got()) == n_got)
    n = len(roon.srv.conns)
    p.stop()
    check('it stops', p.proc.returncode == 0)
    p = start()
    check('after a restart the token still counts', wait_for(lambda: len(roon.srv.conns) > n and hub.shows('7', 6, available=True), 8))
    check('as the same extension too', roon.regs[-1]['extension_id'] == r['extension_id'])

if PART in ('', 'app'):
    print('The app on a remote')
    roon.enabled = False  # from here on only the token lets it in
    roon.zones = {z['zone_id']: z for z in (zone('z1', 'Living Room', state='playing', image_key='x'), zone('z2', 'Küche "2"', state='stopped', title='', artist='', album=''),
                                            zone('z7', 'Attic', title='Früh, "am" [[3|Morgen]]', state='playing'))}
    IMG = 'afd611ddf80b' * 17 + 'a' * 20 # Roon has ids of 32 and of 224 characters, and the long ones begin alike
    assert len(IMG) == 224
    roon.zones['z1']['now_playing']['image_key'] = IMG
    hub.devices = [hub.device('7', 'Living Room')]
    hub.activities = [{'id': '3', 'name': 'Watch "TV"', 'deviceIds': ['5']}, {'id': '10', 'name': 'Roon BR', 'icon': 'x\\', 'deviceIds': ['15', '7']},
                      {'id': '11', 'name': 'Roon Office', 'deviceIds': ['14', '8', '10']}, {'id': '12', 'name': 'Only a step', 'deviceIds': [], 'startSequence': [{'deviceId': '5'}, {'deviceId': '8', 'command': 'Play'}]}]
    hub.activity = '10'
    for c in roon.srv.open_conns():
        c.close()
    wait_for(lambda: hub.shows('7', 5, title='Teardrop', playing='playing'))
    wait_for(lambda: False, 1.7)  # the device list was read again


    def ask(what, slot=2, wait=5, **params):
        """A question as the Hub's gateway sends it; the answer, with how long it took"""
        global n_id
        n_id += 1
        t0 = time.time()
        p.send('app', 'ask', ask=what, id='c%d' % n_id, request_id='c%d' % n_id, app='roon', slot=slot, params=params)
        a = wait_for(lambda: hub.replies.get('c%d' % n_id), wait) or {}
        sizes[what] = max(sizes.get(what, 0), len(json.dumps(a.get('data'), ensure_ascii=False, separators=(',', ':')).encode()))
        return {**a, 'took': time.time() - t0}


    sizes = {}
    silent = lambda: all(z['state'] != 'playing' for z in roon.zones.values())
    a = ask('now')
    d = a['data']
    check('now: the zone of the Hub\'s device', a['ok'] and (d['zone'], d['out'], d['state'], d['title'], d['artist'], d['album']) ==
          ('Living Room', 'o-z1', 2, 'Teardrop', 'Massive Attack', 'Mezzanine'))
    COV = d['img']
    check('a short name for the cover: Roon\'s has 224 characters', len(COV) == 16)
    check('with its time, its settings and the time of day', (d['len'], d['shuffle'], d['repeat'], d['radio'], d['keys']) == (330, 0, 0, 1, 1) and 10 <= d['at'] < 30 and 0 <= d['clock'] < 86400)
    b = ask('now', seq=d['seq'])['data']
    check('asked again: only the time', set(b) == {'seq', 'clock', 'at'} and b['seq'] == d['seq'])
    roon.set('z1', state='paused')
    time.sleep(.1)
    b = ask('now', seq=d['seq'])['data']
    check('and all of it when something changed', b['state'] == 1 and b['title'] == 'Teardrop' and b['seq'] != d['seq'])
    roon.set('z1', state='playing')
    time.sleep(.2)
    z = ask('zones')['data']
    check('zones: the chosen one first, then by name', [(x['i'], x['n'], x['s'], x['t']) for x in z['zones']] ==
          [('o-z1', 'Living Room', 2, 'Teardrop'), ('o-z7', 'Attic', 2, 'Früh, "am" Morgen'), ('o-z2', 'Küche "2"', 0, '')] and z['pick'] == 'o-z1' and z['n'] == 3)
    check('unchanged: said so', set(ask('zones', seq=z['seq'])['data']) == {'seq'})

    n = len(roon.got())
    check('shuffle, repeat and Roon Radio are set to what the app says', all(ask('set', **x)['ok'] for x in ({'shuffle': 1}, {'repeat': 1}, {'repeat': 2}, {'repeat': 0}, {'radio': 0}))
          and [{k: v for k, v in b.items() if k != 'zone_or_output_id'} for b in roon.got()[n:]] == [{'shuffle': True}, {'loop': 'loop'}, {'loop': 'loop_one'}, {'loop': 'disabled'}, {'auto_radio': False}])
    time.sleep(.1)
    d = ask('now')['data']
    check('and show', (d['shuffle'], d['repeat'], d['radio']) == (1, 0, 0))
    n = len(roon.got())
    check('nothing else is set', not ask('set', volume=5)['ok'] and not ask('set', repeat=3)['ok'] and not ask('set', shuffle=7)['ok'] and len(roon.got()) == n)

    check('a zone is chosen', ask('pick', id='o-z7')['ok'] and ask('now')['data']['zone'] == 'Attic')
    check('without a word to Roon', len(roon.got()) == n)
    check('the Hub sees that zone', hub.shows('7', title='Früh, "am" [[3|Morgen]]'))
    check('and the keys go there', after(lambda: send('Pause')) == [{'zone_or_output_id': 'o-z7', 'control': 'pause'}])
    check('a zone Roon does not have is no choice', not ask('pick', id='o-z9')['ok'] and ask('now')['data']['zone'] == 'Attic')
    roon.set('z7', state='playing')
    time.sleep(.2)
    got = after(lambda: send('PowerOff'))
    check('the activity ends: both zones are paused', sorted((b['zone_or_output_id'], b['control']) for b in got) == [('o-z1', 'pause'), ('o-z7', 'pause')])
    check('and the choice with it', ask('now')['data']['zone'] == 'Living Room')
    check('the keys go to the device\'s own zone again', after(lambda: send('Next')) == [{'zone_or_output_id': 'o-z1', 'control': 'next'}])
    ask('pick', id='o-z2')
    del roon.zones['z2']
    roon.changed(zones_removed=['z2'])
    time.sleep(.2)
    check('a chosen zone that goes is no choice any more', ask('now')['data']['zone'] == 'Living Room')
    check('and the keys go to the device\'s own zone again', after(lambda: send('Next')) == [{'zone_or_output_id': 'o-z1', 'control': 'next'}])
    roon.zones['z2'] = zone('z2', 'Küche "2"', state='stopped', title='', artist='', album='')
    roon.changed(zones_added=[roon.zones['z2']])
    time.sleep(.2)
    check('not even when it comes back', ask('now')['data']['zone'] == 'Living Room')

    print('Two rooms')
    KITCHEN = 'Küche "2"'
    hub.devices = [hub.device('7', 'Living Room'), hub.device('8', KITCHEN)]
    wait_for(lambda: hub.shows('8', 5, available=True))
    wait_for(lambda: False, 1.7)
    def now():
        d = ask('now')['data']
        return d.get('zone'), d['keys']


    def run(act, wait=1.1):
        hub.activity = act
        time.sleep(wait)  # an answer of the Hub counts for a second


    check('the first room\'s activity: its zone', now() == ('Living Room', 1))
    run('11')
    check('the other room\'s: the other zone, not the first device\'s', now() == (KITCHEN, 1))
    check('and first in the list', ask('zones')['data']['pick'] == 'o-z2' and ask('zones')['data']['keys'] == 1)
    check('an action is for that zone only', ask('open', h='albums', zone='o-z2')['ok'] and not ask('open', h='albums', zone='o-z1')['ok'])
    run('12')
    check('a device that only a step of the start names counts too', now() == (KITCHEN, 1))
    run('11')
    ask('pick', id='o-z7')
    check('a zone is chosen in this room', now() == ('Attic', 1))
    check('its keys go there', after(lambda: send('Next', zone=KITCHEN)) == [{'zone_or_output_id': 'o-z7', 'control': 'next'}])
    check('those of the other room\'s device do not', after(lambda: send('Next')) == [{'zone_or_output_id': 'o-z1', 'control': 'next'}])
    check('the Hub sees the chosen zone for this device only', hub.shows('8', title='Früh, "am" [[3|Morgen]]') and hub.shows('7', title='Teardrop'))
    for z in ('z1', 'z2', 'z7'):
        roon.set(z, state='playing')
    time.sleep(.2)
    check('Off for the other room\'s device pauses its zone only', after(lambda: send('PowerOff')) == [{'zone_or_output_id': 'o-z1', 'control': 'pause'}])
    check('and leaves this choice', now() == ('Attic', 1))
    roon.set('z1', state='playing')
    time.sleep(.2)
    got = after(lambda: send('PowerOff', zone=KITCHEN))
    check('Off here pauses the chosen zone and this room\'s, never the other room\'s', sorted((b['zone_or_output_id'], b['control']) for b in got) == [('o-z2', 'pause'), ('o-z7', 'pause')] and roon.zones['z1']['state'] == 'playing')
    check('and the choice is over', now() == (KITCHEN, 1))
    ask('pick', id='o-z7')
    run('10', 2.4)
    check('another activity without an Off before it: the choice is over too', after(lambda: send('Next', zone=KITCHEN)) == [{'zone_or_output_id': 'o-z2', 'control': 'next'}])
    check('and the app is in the other room', now() == ('Living Room', 1))
    run('11', 0)
    ask('pick', id='o-z7')
    check('a choice right after the activity changed is this one\'s', after(lambda: send('Next')) == [{'zone_or_output_id': 'o-z1', 'control': 'next'}] and now() == ('Attic', 1))
    run('10')
    now()
    hub.broken = '/api/activities'
    run('11')
    check('the Hub does not say which devices: no zone, rather than the wrong one', now() == (None, 0))
    hub.broken = '/api/activity'
    run('10')
    check('still none', now() == (None, 0))
    hub.broken = None
    run('10')
    check('and then the right one', now() == ('Living Room', 1))
    hub.broken = '/api/activity'
    time.sleep(1.1)
    check('no answer from the Hub: what it said last counts', now() == ('Living Room', 1))
    hub.broken = None
    for act, what in (('3', 'an activity without Roon'), ('-1', 'no activity')):
        run(act)
        check(what + ', two devices: no zone until one is chosen', now() == (None, 0) and 'want' not in ask('now')['data'] and ask('pick', id='o-z7')['ok'] and now() == ('Attic', 0))
        check('which moves no key', after(lambda: (send('Next'), send('Next', zone=KITCHEN))) == [{'zone_or_output_id': 'o-z1', 'control': 'next'}, {'zone_or_output_id': 'o-z2', 'control': 'next'}])
    run('10')
    check('and is over when an activity runs', now() == ('Living Room', 1))
    roon.deaf = {'transfer_zone'}
    roon.set('z1', state='paused')
    roon.set('z7', state='paused')
    time.sleep(.2)
    slow = roon.on
    def late(c, data):
        if b'transfer_zone' in data:
            time.sleep(.6)
            roon.deaf = set()
            hub.activity = '11'
        slow(c, data)


    roon.srv.on_binary = late
    ask('move', id='o-z7')
    roon.srv.on_binary = slow
    roon.deaf = set()
    time.sleep(1.1)
    check('a move that ends in another activity chooses nothing there', now() == (KITCHEN, 1) and after(lambda: send('Next', zone=KITCHEN)) == [{'zone_or_output_id': 'o-z2', 'control': 'next'}])
    z2 = roon.zones.pop('z2')
    roon.changed(zones_removed=['z2'])
    time.sleep(.2)
    d = ask('now')['data']
    check('this room\'s player is still off: its zone\'s name, not another zone', 'zone' not in d and d['want'] == KITCHEN and d['keys'] == 1)
    roon.zones['z2'] = z2
    roon.changed(zones_added=[z2])
    time.sleep(.2)
    check('and the zone when it comes', now() == (KITCHEN, 1) and 'want' not in ask('now')['data'])
    hub.activities[2]['deviceIds'] = ['14', '7']
    wait_for(lambda: now() == ('Living Room', 1), 4)
    check('the activity gets another device: that one', now() == ('Living Room', 1))
    hub.activities[2]['deviceIds'] = ['14', '8', '10']
    hub.asked.clear()
    time.sleep(3.2)
    check('nothing chosen and no app: the Hub is not asked what runs', not [x for _, x in hub.asked if 'activit' in x])
    hub.activity = '10'
    hub.devices = [hub.device('7', 'Living Room')]
    wait_for(lambda: False, 1.7)
    run('3')
    check('one device, an activity without it: its zone, and a choice is the app\'s alone', now() == ('Living Room', 0) and ask('pick', id='o-z7')['ok'] and now() == ('Attic', 0)
          and after(lambda: send('Next')) == [{'zone_or_output_id': 'o-z1', 'control': 'next'}])
    run('10')
    check('back', now() == ('Living Room', 1))
    roon.zones['z1'] = zone('z1', 'Living Room', state='playing')
    roon.zones['z1']['now_playing']['image_key'] = IMG
    roon.zones['z2'] = zone('z2', KITCHEN, state='stopped', title='', artist='', album='')
    roon.zones['z7'] = zone('z7', 'Attic', title='Früh, "am" [[3|Morgen]]', state='playing')
    roon.changed(zones_changed=list(roon.zones.values()))
    time.sleep(.2)

    print('Moving music')
    def moved(**want):
        """The calls of a move, as (call, control or None, zone)"""
        n = len(roon.got())
        a = ask('move', **want)
        time.sleep(.5)
        return a, [(b.get('control', 'transfer'), b.get('zone_or_output_id') or (b['from_zone_or_output_id'], b['to_zone_or_output_id'])) for b in roon.got()[n:]]


    roon.set('z1', state='playing')
    roon.set('z7', state='playing')
    time.sleep(.2)
    a, got = moved(id='o-z7')
    check('both zones are paused first, then the music goes', a['ok'] and got == [('pause', 'o-z1'), ('pause', 'o-z7'), ('transfer', ('o-z1', 'o-z7'))])
    check('it arrives paused', roon.zones['z7']['state'] == 'paused' and silent())
    d = ask('now')['data']
    check('and its zone is the chosen one', (d['zone'], d['state'], d['title']) == ('Attic', 1, 'Teardrop'))
    a, got = moved(id='o-z1')
    check('paused music moves without another pause', a['ok'] and got == [('transfer', ('o-z7', 'o-z1'))] and silent())
    check('the device\'s own zone again', ask('now')['data']['zone'] == 'Living Room')
    roon.wakes = True
    a, got = moved(id='o-z2')
    check('a zone that starts by itself is paused at once', a['ok'] and got == [('transfer', ('o-z1', 'o-z2')), ('pause', 'o-z2')] and silent())
    roon.wakes = False
    check('there is nothing to move from an empty zone', not (ask('pick', id='o-z1'), ask('move', id='o-z7'))[1]['ok'])
    ask('pick', id='o-z2')
    check('nor to where it is, or to nowhere', not ask('move', id='o-z2')['ok'] and not ask('move', id='nowhere')['ok'])
    a, got = moved(id='o-z1')
    got = after(lambda: send('Play'))
    check('a Play right after a move is the user\'s: it stays', [b['control'] for b in got] == ['play'] and roon.zones['z1']['state'] == 'playing')
    roon.deaf = {'control'}
    a, got = moved(id='o-z7')
    check('Roon does not pause: nothing is moved', not a['ok'] and 'nothing was moved' in a['reason'] and [x[0] for x in got] == ['pause'])
    check('and the Hub hears within its 5 s', a['took'] < 4.8)
    roon.deaf, roon.refuse = set(), {'control'}
    a, got = moved(id='o-z7')
    check('Roon refuses to pause: the same, at once', not a['ok'] and 'NotAllowed' in a['reason'] and got == [] and a['took'] < 1)
    roon.refuse = set()
    roon.set('z1', state='playing', is_pause_allowed=False)
    time.sleep(.1)
    a, got = moved(id='o-z7')
    check('live radio is stopped, as it cannot pause', a['ok'] and got == [('stop', 'o-z1'), ('transfer', ('o-z1', 'o-z7'))] and silent())
    ask('move', id='o-z1')
    roon.set('z1', **zone('z1', 'Living Room'))
    time.sleep(4.1)  # a zone that starts later is somebody's wish
    n = len(roon.got())
    roon.set('z1', state='playing')
    time.sleep(.3)
    check('later on a zone may play', len(roon.got()) == n)
    roon.set('z1', state='paused')

    print('Roon\'s lists')
    def whole(d, h, slot=2):
        """The rows of the list that is open, asked for as the app does until all are there"""
        items = list(d['items'])
        while len(items) < d['count']:
            more = ask('page', slot=slot, h=h, at=len(items), n=6)['data']['items']
            if not more:
                break
            items += more
        return items


    a = ask('open', h='albums', zone='o-z1', n=12)
    d = a['data']
    check('a list from its top', a['ok'] and (d['title'], d['count'], d['level'], d['act'], d['at'], len(d['items'])) == ('Albums', 60, 0, 0, 0, len(d['items'])) and 3 <= len(d['items']) < 12)
    check('a row: Roon\'s links are names', d['items'][0] == {'k': '0:0', 't': 'Kind of Blue', 's': 'Miles Davis & John "Trane" Coltrane', 'h': 'l'})
    rows = d['items']
    pages = 0
    while len(rows) < 60 and pages < 60:
        d = ask('page', h='albums', at=len(rows), n=6)['data']
        pages += 1
        if d['at'] != len(rows) or not 1 <= len(d['items']) <= 6:
            break
        rows += d['items']
    check('all the rows in short pages, without what is known already', len(rows) == 60 and [x['k'] for x in rows] == ['0:%d' % i for i in range(60)] and set(d) == {'count', 'at', 'items'} and pages < 20)
    album = ask('open', h='albums', key='0:0', zone='o-z1')['data']
    album['items'] = whole(album, 'albums')
    check('an album: to play, and its tracks', (album['title'], album['level'], [x['h'] for x in album['items']]) == ('Kind of Blue', 1, ['m', 'x'] + ['m'] * 5))
    act = ask('open', h='albums', key='1:0', zone='o-z1')['data']
    act['items'] = whole(act, 'albums')
    check('Roon\'s own actions', act['act'] == 1 and [(x['t'], x['h']) for x in act['items']] == [(x, 'a') for x in ACTIONS])
    check('nothing plays yet', silent())
    check('another remote has its own place in the lists', ask('open', slot=3, h='albums', zone='o-z1')['data']['level'] == 0)
    check('back, to the row it came from', (lambda d: (d['level'], d['at']))(ask('open', h='albums', back=1, zone='o-z1', at=3)['data']) == (1, 3))
    d = ask('open', h='albums', back=1, zone='o-z1', at=500)['data']
    check('a row that is not there: the first', d['level'] == 0 and d['at'] == 0)
    ask('open', h='albums', key='0:0', zone='o-z1')
    ask('open', h='albums', key='1:0', zone='o-z1')
    n = len(roon.lists.calls)
    a = ask('open', h='albums', key='2:0', zone='o-z7')
    check('the zone on the screen is not the chosen one: nothing plays', not a['ok'] and len(roon.lists.calls) == n and silent())
    a = ask('open', h='albums', key='2:0', zone='o-z1')
    check('an action, on the chosen zone', a['data'] == {'done': 1} and roon.lists.calls[-1]['zone_or_output_id'] == 'o-z1' and roon.zones['z1']['state'] == 'playing')
    roon.set('z1', state='paused')
    check('a key from a list that is gone', 'InvalidItemKey' in ask('open', h='albums', key='7:0', zone='o-z1')['reason'])
    ask('open', h='internet_radio', zone='o-z1')
    check('Roon\'s message', ask('open', h='internet_radio', key='0:1', zone='o-z1')['data'] == {'msg': 'Station X is off', 'err': 1})
    d = ask('open', h='playlists', zone='o-z1')['data']
    check('an empty list', d['count'] == 0 and d['items'] == [])
    d = ask('open', h='genres', zone='o-z1', n=50)['data']
    rows = whole(d, 'genres')
    check('long names are cut, and as many rows as fit', 2 <= len(d['items']) < 6 and len(rows) == 51 and [x['h'] for x in rows[:3]] == ['x', 'x', 'l'] and all(len(x['t'].encode()) <= 48 for x in rows))
    fits = []
    for roon.lists.pad in range(1, 145):
        a = ask('open', h='artists', zone='o-z1', n=50)
        fits.append(a['ok'] and len(a['data']['items']) > 1 and len(json.dumps(a['data'], separators=(',', ':'))))
    check('answers of every length up to the most are whole', all(fits) and 340 < max(fits) <= 360)
    check('no list but these', not ask('open', h='settings', zone='o-z1')['ok'] and not ask('open', h='browse', zone='o-z1')['ok'])
    roon.deaf = {'browse'}
    a = ask('open', h='albums', zone='o-z1')
    check('Roon says nothing: so does the app hear', not a['ok'] and 'does not answer' in a['reason'] and a['took'] < 4.8)
    roon.deaf = set()

    print('Covers')
    roon.cover = COVER


    def cover(key=None, wait=5):
        parts = [ask('cover', key=key or COV, size=92, at=0, wait=wait)]
        while parts[-1]['ok'] and sum(len(base64.b64decode(x['data']['d'])) for x in parts) < parts[0]['data']['size'] and len(parts) < 60:
            parts.append(ask('cover', key=key or COV, size=92, at=sum(len(base64.b64decode(x['data']['d'])) for x in parts)))
        return parts


    def pictured(key):
        roon.zones['z1']['now_playing']['image_key'] = key
        roon.changed(zones_changed=[roon.zones['z1']])
        time.sleep(.2)
        return ask('now')['data']['img']


    pictured(IMG)
    parts = cover()
    raw = b''.join(base64.b64decode(x['data']['d']) for x in parts if x['ok'])
    check('a cover, made small, in short parts', len(COVER) > 6000 and 1000 < len(raw) < 2000 and len(raw) == parts[0]['data']['size'] and len(parts) == -(-len(raw) // 180))
    check('without its header, whose size comes with the first part', raw[-2:] == b'\xff\xd9' and raw[:2] != b'\xff\xd8' and [('w' in x['data'], 'h' in x['data']) for x in parts] == [(True, True)] + [(False, False)] * (len(parts) - 1) and (parts[0]['data']['w'], parts[0]['data']['h']) == (92, 92))
    check('Roon was asked once, for a small one', roon.images == [{'image_key': IMG, 'scale': 'fit', 'width': 92, 'height': 92, 'format': 'image/jpeg'}])
    other = IMG[:-1] + 'b'
    name = pictured(other)
    check('a cover whose id differs at its end is another one', name != COV and ask('cover', key=name, size=92, at=0)['ok'] and roon.images[-1]['image_key'] == other and len(roon.images) == 2)
    check('no such cover, no such part', not ask('cover', key='none')['ok'] and not ask('cover', key=IMG)['ok'] and not ask('cover', key='')['ok'] and not ask('cover', key=name, at=99999)['ok'] and not ask('cover', key='a"b')['ok'] and not ask('cover', key=name, size=9000)['ok'] and len(roon.images) == 2)

    check('an id that is too long is none, not cut', pictured('a' * 400) == '')
    wide = b'\xff\xc0\x00\x11\x08\x23\x28\x23\x28'
    for k, bad in enumerate((b'\xff\xd8' + bytes(i * 7 % 256 for i in range(6998)), COVER[:300], b'\x89PNG\r\n' + COVER, b'\xff\xd8', COVER + b'x' * 24576, COVER.replace(COVER[COVER.index(b'\xff\xc0'):][:9], wide))):
        roon.cover = COVER
        fine = cover(pictured('good%d' % k))[-1]['ok']
        roon.cover = bad
        a = ask('cover', key=pictured('bad%d' % k), size=92, at=0)
        check('a picture that cannot be read: no cover, and why (%d)' % k, fine and not a['ok'] and 'no such picture' in a['reason'] and ask('now')['ok'])
    roon.cover = COVER
    check('and the next one comes again', cover(pictured(IMG))[-1]['ok'] and ask('now')['data']['img'] == COV)

    print('As short as the radio needs')
    keep = dict(roon.zones)
    long = ['A "title" of some length %s' % ('x' * 60), 'Ж' * 60, '\\"' * 40]
    for i in range(20):
        roon.zones['y%d' % i] = zone('y%d' % i, 'Zone %02d %s' % (i, 'n' * 50), title=long[i % 3], artist=long[(i + 1) % 3], album=long[(i + 2) % 3])
        roon.zones['y%d' % i]['now_playing']['image_key'] = IMG
    roon.changed(zones_added=[roon.zones['y%d' % i] for i in range(20)])
    time.sleep(.3)


    def all_zones():
        d = ask('zones')['data']
        got, seq, asked = list(d['zones']), d['seq'], 1
        while len(got) < d['n'] and asked < 40:
            m = ask('zones', **{'from': len(got)})['data']
            asked += 1
            if m['seq'] != seq or not m['zones']:
                break
            got += m['zones']
        return got, asked


    got, asked = all_zones()
    check('many zones come in parts, each once', len(got) == 23 and len({x['i'] for x in got}) == 23 and got[0]['i'] == 'o-z1' and asked > 5)
    seq = ask('zones')['data']['seq']
    roon.set('y19', state='playing' if roon.zones['y19']['state'] != 'playing' else 'paused')
    time.sleep(.2)
    check('a change in the last part tells in the first', ask('zones', seq=seq)['data']['seq'] != seq)
    for i in range(3):
        ask('pick', id='o-y%d' % i)
        d = ask('now')['data']
        check('long texts are cut until they fit, and are whole letters (%d)' % i, d['out'] == 'o-y%d' % i and all(len(d[k].encode()) >= 20 for k in ('title', 'artist', 'album')) and d['img'] == COV and 'seq' in d and 'at' in d)
    ask('pick', id='o-z1')
    roon.zones = keep
    roon.changed(zones_removed=['y%d' % i for i in range(20)])
    time.sleep(.2)
    check('an unknown question', not ask('volume')['ok'] and not ask('start_pair')['ok'])
    n_id += 1
    p.clear_status()
    p.send('app', 'start_pair', ask='nothing', id='c%d' % n_id, app='roon', slot=2, params={'action': 'start_pair', 'host': '127.0.0.9'})
    check('an app never starts pairing', (wait_for(lambda: hub.replies.get('c%d' % n_id), 5) or {}).get('ok') is False and not p.status(1))
    print('  the longest answers:', dict(sorted(sizes.items())))
    check('no answer is longer than the radio brings in 2.5 s at its slowest', max(sizes.values()) <= 440 and max(v for k, v in sizes.items() if k != 'now') <= 360 and sizes['cover'] <= 290)
    check('still no volume call', {n for _, n, _ in roon.calls} <= {'subscribe_zones', 'get_zones', 'control', 'seek', 'change_settings', 'transfer_zone', 'browse'})
    roon.mute = True
    for c in roon.srv.open_conns():
        c.close()
    time.sleep(.3)
    check('without Roon it says so', 'not connected' in ask('now')['reason'])
    roon.mute = False
    hub.shows('7', 8, available=True)
    hub.devices = [hub.device('7', 'living room'), hub.device('8', 'Küche "2"'), hub.device('11', 'Attic')]
    roon.zones['z7'] = zone('z7', 'Garden')
    hub.devices[2] = hub.device('11', 'Garden')
    for c in roon.srv.open_conns():
        c.close()
    time.sleep(1)

    print('Connect')
    pair()
    s = p.status(4)
    check('all zones found', s and s['ok'] and '3 zones' in s['message'])
    hub.devices = [hub.device('7', 'Lving Room')]
    pair()
    s = p.status(4)
    check('a wrong name: it lists what Roon has', s and not s['ok'] and "'Lving Room'" in s['message'] and 'Living Room' in s['message'] and 'Garden' in s['message'])
    hub.devices = [hub.device('7', '')]
    pair()
    s = p.status(4)
    check('no name yet: the same', s and not s['ok'] and 'set the zone' in s['message'] and 'Garden' in s['message'])
    hub.devices = [hub.device('7', 'Living Room', port=1)]
    pair()
    s = p.status(4)
    check('nothing at that address', s and not s['ok'] and 'No Roon Server at 127.0.0.1:1' in s['message'])
    hub.devices = [hub.device('7', 'Living Room', host='slow.test')]
    pair()
    s = p.status(4)
    check('a name that cannot be looked up', s and not s['ok'] and "set the server's IP address" in s['message'])
    hub.devices = []
    pair()
    s = p.status(4)
    check('no device: save it first', s and not s['ok'] and 'Save the device' in s['message'])
    check('and no connection is kept', wait_for(lambda: not roon.srv.open_conns(), 3))
    hub.devices = [hub.device('7', 'Living Room')]
    os.unlink(token_file)
    pair()
    wait_for(lambda: roon.regs and 'token' not in roon.regs[-1], 3)
    for c in roon.srv.open_conns():
        roon.send(c, 'COMPLETE NotAllowed', c.reg)
    s = p.status(4)
    check('Roon turns it down', s and not s['ok'])
p.stop()
log = open('p/plugin.log').read()
check('the token is not in the log', 'SECRET' not in log and 'tok"en' not in log)
print('%d checks failed' % len(failures) if failures else 'ALL PASSED')
sys.exit(1 if failures else 0)
