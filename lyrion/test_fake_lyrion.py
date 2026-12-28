#!/usr/bin/env python3
"""lyrion against a fake Lyrion Music Server and a fake Hub (its API on 127.0.0.1:18090 and its report
socket). The plugin is built with -DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000
-DRETRY_MS=500 -DJOB_TTL_MS=2500 -DANSWER_MS=1500 -DTELL_S=1 -DPAIR_MS=4000, and with a name lookup that
hangs (scripts/slow_resolve.h). The answers have the form of a server 9.1.1.
Usage: test_fake_lyrion.py <bin> <work> [keys|app|outages]"""
import base64, http.server, json, os, re, shutil, socket, sys, threading, time, urllib.parse, zlib, struct
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
import fake_ws  # noqa: E402
from fake_ws import Plugin, failures, wait_for  # noqa: E402

BIN = os.path.abspath(sys.argv[1])
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])  # a socket path has room for 107 bytes: relative ones always fit
shutil.rmtree('p', ignore_errors=True)
HUB_PORT, LMS_PORT = 18090, 19000
A6, BR, DEN = '80:0a:80:00:00:01', 'b8:13:32:00:00:02', 'bb:bb:78:00:00:03'
JPG = open(HERE + '/test_cover.jpg', 'rb').read()


def png(w, h, px):
    part = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    return b'\x89PNG\r\n\x1a\n' + part(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) + part(b'IDAT', zlib.compress((b'\0' + bytes(px) * w) * h)) + part(b'IEND', b'')


def track(i, title, artist='Talking Heads', album='Fear Of Music', dur=221.5, **more):
    return {'id': i, 'title': title, 'artist': artist, 'album': album, 'duration': dur, 'coverid': '7e6a77%02x' % i, 'coverart': '1', **more}


def player(name, mode='stop', queue=(), at=0, **more):
    return {'name': name, 'mode': mode, 'queue': list(queue), 'cur': 0, 'time': at, 'shuffle': 0, 'repeat': 0, 'volume': 100, 'power': 1, 'connected': 1, 'seek': 1, 't': time.time(), 'more': {}, **more}


FEAR = [track(1, 'I Zimbra'), track(2, 'Mind'), track(3, 'Früh "am" Morgen'), track(4, 'Cities')]
STATION = {'id': '-94', 'title': 'We Shall Meet Again', 'artist': 'Shane Morris', 'coverid': '-94', 'coverart': '0', 'duration': '0', 'remote_title': 'Drone Zone 256k MP3',
           'artwork_url': '/imageproxy/https%3A%2F%2Fx.example%2Fdrone.png/image.png'}
FAVS = [{'name': 'Drone Zone', 'type': 'audio', 'isaudio': 1, 'hasitems': 0}, {'name': 'Folder', 'type': 'link', 'isaudio': 0, 'hasitems': 1},
        {'name': 'An Album', 'type': 'playlist', 'isaudio': 1, 'hasitems': 1}, {'name': 'Search', 'type': 'search', 'isaudio': 0, 'hasitems': 1},
        {'name': 'Set your password', 'type': 'textarea', 'isaudio': 0, 'hasitems': 1}, {'name': 'Main Mix', 'type': 'outline', 'isaudio': 1, 'hasitems': 1}]
ALBUMS = [('Album %04d %s' % (i, '\u0416' * 40 if i % 7 == 3 else 'x'), 'Artist "%d"' % i) for i in range(5131)]


class Lms:
    def __init__(self):
        self.players = {A6: player('DMP-A6', 'pause', FEAR, 83), BR: player('WiiM "BR"', 'play', [STATION], 15382.19), DEN: player('Marantz', more={})}
        self.rpc, self.paths, self.streams, self.posts, self.lag, self.mute, self.code, self.split, self.dead = [], [], [], [], {}, False, 200, 0, False
        self.lock = threading.Lock()
        self.open()

    def open(self):
        self.srv = socket.create_server(('127.0.0.1', LMS_PORT), reuse_port=True)
        threading.Thread(target=self.accept, args=(self.srv,), daemon=True).start()

    def accept(self, srv):
        while True:
            try:
                c, _ = srv.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def stop(self):
        self.srv.shutdown(socket.SHUT_RDWR)
        self.srv.close()
        self.drop()

    def drop(self):
        for s in self.streams:
            try:
                s['c'].shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.streams = []

    def head(self, n, kind='application/json', code=200):
        return ('HTTP/1.1 %d OK\r\nServer: Lyrion Music Server (9.1.1)\r\n%s\r\nContent-Type: %s\r\n\r\n' % (code, 'Transfer-Encoding: chunked' if n is None else 'Content-Length: %d' % n, kind)).encode()

    def serve(self, c):
        f = c.makefile('rb')
        try:
            while True:
                line = f.readline().decode().split()
                if not line:
                    break
                h = {}
                while (x := f.readline().strip()):
                    k, v = x.decode().split(': ', 1)
                    h[k.lower()] = v
                body = f.read(int(h.get('content-length', 0)))
                if self.mute:
                    time.sleep(30)
                if self.code != 200:
                    c.sendall(self.head(0, code=self.code))
                    break
                if line[0] == 'GET':
                    self.paths.append(line[1])
                    b, kind = self.cover(line[1])
                    c.sendall(self.head(len(b), kind, 200 if b else 404) + b)
                    break
                if line[1] == '/jsonrpc.js':
                    pid, cmd = json.loads(body)['params']
                    self.rpc.append((time.time(), pid, cmd))
                    time.sleep(self.lag.get(cmd[0], 0))
                    r = self.run(pid, [str(x) for x in cmd])
                    if r is None:
                        break  # as the real one does for a player it does not have
                    b = json.dumps({'id': 1, 'method': 'slim.request', 'params': [pid, cmd], 'result': r}, ensure_ascii=False).encode()
                    c.sendall(self.head(len(b)) + b)
                    break
                self.cometd(c, json.loads(body))
        except OSError:
            pass
        finally:
            if not any(s['c'] is c for s in self.streams):
                c.close()

    def cometd(self, c, msgs):
        self.posts.append(msgs)
        if msgs[0]['channel'] == '/meta/handshake':
            b = json.dumps([{'successful': True, 'channel': '/meta/handshake', 'clientId': 'c%d' % len(self.posts), 'advice': {'reconnect': 'retry'}}]).encode()
            return c.sendall(self.head(len(b)) + b)
        cid = msgs[0]['clientId']
        s = next((s for s in self.streams if s['id'] == cid), None)
        if msgs[0]['channel'] == '/meta/connect':
            s = {'id': cid, 'c': c, 'subs': {}}
            c.sendall(self.head(None))
            self.streams.append(s)
            self.push(s, [{'channel': '/meta/connect', 'successful': True, 'clientId': cid, 'advice': {'interval': 5000}}])
        subs = [m for m in msgs if m['channel'] == '/slim/subscribe']
        if msgs[0]['channel'] != '/meta/connect':
            b = json.dumps([{'channel': '/slim/subscribe', 'successful': True, 'clientId': cid} for _ in subs]).encode()
            c.sendall(self.head(len(b)) + b)
        for m in subs if s else ():
            pid, cmd = m['data']['request']
            s['subs'][m['data']['response']] = (pid, [str(x) for x in cmd])
            self.tell(s, m['data']['response'])
        if msgs[0]['channel'] == '/meta/connect':
            threading.Thread(target=self.beat, args=(s,), daemon=True).start()

    def beat(self, s):
        while s in self.streams:
            time.sleep(1)
            for ch in list(s['subs']):
                if not self.dead:
                    self.tell(s, ch)

    def tell(self, s, ch):
        with self.lock:  # so that an older state never comes after a newer one
            r = self.run(*s['subs'][ch])
            if r is not None:
                self.push(s, [{'channel': ch, 'id': 'x', 'ext': {'priority': ''}, 'data': r}])

    def push(self, s, msgs):
        b = json.dumps(msgs, ensure_ascii=False).encode()
        cut = [b[i:i + self.split] for i in range(0, len(b), self.split)] if self.split else [b]
        try:
            for x in cut:
                s['c'].sendall(b'%X\r\n' % len(x) + x + b'\r\n')
        except OSError:
            pass

    def changed(self, pid=None):
        for s in list(self.streams):
            for ch, (p, _) in list(s['subs'].items()):
                if p == (pid or ''):
                    self.tell(s, ch)

    def set(self, pid, **more):
        p = self.players[pid]
        if 'time' in more or 'mode' in more:
            p['time'] = self.at(p)
            p['t'] = time.time()
        p.update(more)
        self.changed(pid)

    def at(self, p):
        return p['time'] + (time.time() - p['t'] if p['mode'] == 'play' else 0)

    def status(self, pid, start, n):
        p = self.players[pid]
        q, cur = p['queue'], p['cur']
        r = {'player_name': p['name'], 'player_connected': 1, 'mode': p['mode'], 'time': self.at(p), 'power': p['power'], 'mixer volume': p['volume'], 'playlist shuffle': p['shuffle'],
             'playlist repeat': p['repeat'], 'playlist_tracks': len(q), 'current_title': 'Decoy [SomaFM]'}
        if q:
            r['playlist_cur_index'] = str(cur)
            at = cur if start == '-' else int(start)
            r['playlist_loop'] = [{'playlist index': at + i, **t} for i, t in enumerate(q[at:at + int(n)])]
            if str(q[cur]['id'])[0] == '-':
                r.update(remote=1, remoteMeta=q[cur])
            else:
                r['duration'] = q[cur]['duration']
                r['can_seek'] = p['seek']
        return {**r, **p['more']}

    def page(self, name, rows, at, n):
        return {'count': len(rows), name: rows[int(at):int(at) + int(n)]}

    def run(self, pid, cmd):
        tag = dict(x.split(':', 1) for x in cmd if ':' in x)
        if cmd[0] == 'serverstatus':
            return {'version': '9.1.1', 'players_loop': [{'playerid': i, 'name': p['name'], 'connected': p['connected'], 'isplaying': int(p['mode'] == 'play'), 'power': p['power'], 'uuid': None}
                                                         for i, p in self.players.items()]}
        if pid not in self.players or not self.players[pid]['connected']:
            return None
        p = self.players[pid]
        if cmd[0] == 'status':
            return self.status(pid, cmd[1], cmd[2])
        if cmd[0] in ('radios', 'apps'):
            rows = [{'cmd': 'somafm', 'name': 'SomaFM', 'type': 'xmlbrowser', 'weight': 1}, {'cmd': 'find', 'name': 'Search TuneIn', 'type': 'xmlbrowser_search'}]
            return self.page(cmd[0] + 's_loop', rows, cmd[1], cmd[2])
        if cmd[1:2] == ['items']:
            base = tag.get('item_id', 'c57d98f0')
            return {'title': 'x', **self.page('loop_loop', [{'id': '%s.%d' % (base, i), **f} for i, f in enumerate(FAVS)], cmd[2], cmd[3])}
        if cmd[0] == 'playlists':
            if cmd[1] == 'tracks':
                return self.page('playlisttracks_loop', FEAR, cmd[2], cmd[3])
            return self.page('playlists_loop', [{'id': 274348, 'playlist': 'Road Trip', 'url': 'x'}], cmd[1], cmd[2])
        if cmd[0] == 'albums':
            return self.page('albums_loop', [{'id': 100 + i, 'album': a, 'artist': b, 'favorites_title': 'decoy'} for i, (a, b) in enumerate(ALBUMS)][:3 if 'artist_id' in tag else None], cmd[1], cmd[2])
        if cmd[0] == 'artists':
            return self.page('artists_loop', [{'id': 7, 'artist': 'Talking Heads', 'favorites_url': 'x'}], cmd[1], cmd[2])
        if cmd[0] == 'titles':
            return self.page('titles_loop', FEAR, cmd[1], cmd[2])
        now = p['mode']
        if cmd[0] == 'play':
            self.set(pid, mode='play')
        elif cmd[0] == 'pause':
            self.set(pid, mode='pause' if now == 'play' else now)
        elif cmd[0] == 'stop':
            self.set(pid, mode='stop', time=0)
        elif cmd[0] == 'time':
            self.set(pid, time=self.at(p) + int(cmd[1]))
        elif cmd[:2] == ['playlist', 'index']:
            to = int(cmd[2]) + (p['cur'] if cmd[2][0] in '+-' else 0)
            self.set(pid, cur=to % max(1, len(p['queue'])), time=0, mode='play')
        elif cmd[:2] in (['playlist', 'shuffle'], ['playlist', 'repeat']):
            self.set(pid, **{cmd[1]: int(cmd[2])})
        elif cmd[0] == 'playlistcontrol' or cmd[1:2] == ['playlist']:
            if cmd[2:3] == ['play'] or tag.get('cmd') == 'load':
                self.set(pid, mode='play', time=0)
        else:
            return None
        return {}

    def cover(self, path):
        if 'png' in path.rsplit('.', 1)[-1]:
            return png(92, 92, [255, 0, 0, 0]), 'image/png'
        return (JPG, 'image/jpeg') if '_92x92_o.jpg' in path and 'none' not in path else (b'', 'text/html')

    def got(self):
        """What changed something: (player, command)"""
        ask = ('status', 'serverstatus', 'radios', 'apps', 'albums', 'artists', 'titles')
        return [(p, c) for _, p, c in self.rpc if c[0] not in ask and c[1:2] not in (['items'], ['tracks']) and not (c[0] == 'playlists')]


class Hub:
    def __init__(self):
        self.devices, self.caps = [], ['device_state', 'device_state_media']
        self.activity, self.activities = '-1', []
        hub = self

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                b = json.dumps({'devices': hub.devices} if 'inventory' in self.path else {'activities': hub.activities} if self.path == '/api/activities'
                               else {'activity': hub.activity, 'state': 2} if self.path == '/api/activity' else {'capabilities': hub.caps}, indent=1).encode()
                self.send_response(200)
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

    def device(self, did, want, host='127.0.0.1', **more):
        return {'id': did, 'name': 'x', 'plugin': 'lyrion', 'stateSource': 'plugin', 'commands': [{'name': 'player'}], 'config': {'host': host, 'port': LMS_PORT, 'player': want, **more}}

    def state(self, did):
        return next((x for x in self.reports[-1][1]['states'] if x['device'] == did), None) if self.reports else None

    def shows(self, did, timeout=5, **want):
        ok = wait_for(lambda: (s := self.state(did)) and all(s.get(k) == v for k, v in want.items()), timeout)
        if not ok:
            print('     ', self.state(did))
        return bool(ok)


lms, hub = Lms(), Hub()
hub.devices = [hub.device('7', 'dmp-a6'), hub.device('8', 'WiiM "BR"'), {'id': '9', 'plugin': 'other', 'config': {'host': 'x', 'player': 'y'}}]
hub.activities = [{'id': '1', 'name': 'Office', 'deviceIds': ['3', '7']}, {'id': '2', 'name': 'BR', 'deviceIds': ['8']}, {'id': '3', 'name': 'TV', 'deviceIds': ['3']}]
n_id = 0
p = Plugin(BIN, 'p', 'lyrion', {'HARMONY_HUB_SOCKET': 'hub.sock'})


def reply(t=3):
    return wait_for(lambda: hub.replies.get('c%d' % n_id), t)


def send(cmd, action='tap', want='DMP-A6', wait=True, **more):
    global n_id
    n_id += 1
    p.send(cmd, action, id='c%d' % n_id, **{'host': '127.0.0.1', 'port': LMS_PORT, 'player': want, **more})
    return reply() if wait else None


def app(what, slot=1, **params):
    """A question of the app: the answer's data, or the reason as text"""
    global n_id
    n_id += 1
    p.send('app', 'ask', ask=what, id='c%d' % n_id, slot=slot, params=params)
    r = reply(6)
    size.append(len(json.dumps(r.get('data'), ensure_ascii=False, separators=(',', ':')).encode()) if r else 0)
    return r['data'] if r and r['ok'] else r and r['reason']


last = []  # for a check that fails


def after(fn, wait=.5):
    n = len(lms.got())
    fn()
    time.sleep(wait)
    last[:] = lms.got()[n:]
    return list(last)


size = []


def check(name, ok):
    fake_ws.check(name, ok)
    if not ok:
        print('      last commands:', last)


def hold(key):
    send(key, 'press')
    for _ in range(3):
        time.sleep(.1)
        send(key, 'repeat')
    send(key, 'release')


def go(h, *keys, player=A6, slot=1, n=6):
    d = app('open', slot, h=h, player=player, at=0, n=n)
    for k in keys:
        r = next((x for x in d['items'] if x['t'] == k), None)
        if not r:
            return 'no row ' + k
        d = app('open', slot, h=h, player=player, key=r['k'], t=r['t'], at=0, n=n)
        if not isinstance(d, dict):
            return d
    return d


def cover(key, size=92):
    data, d = b'', None
    while d is None or len(data) < d['size']:
        d = app('cover', key=key, size=size, at=len(data))
        if not isinstance(d, dict):
            return d
        data += base64.b64decode(d['d'])
    return data


def img():
    return app('now', seq=-1)['img']


PART = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PART', '')  # keys, app or outages; none: all
if PART in ('', 'keys'):
    print('Connection and state')
    check('it connects and asks for the players', wait_for(lambda: lms.streams, 4))
    check('state, title, artist, album and time', hub.shows('7', available=True, power='on', playing='paused', title='I Zimbra', artist='Talking Heads', album='Fear Of Music', elapsed=83, duration=221))
    check('no volume is reported', hub.state('7')['volume'] is None and hub.state('7')['muted'] is None)
    check('radio: song, artist and station, and no time', hub.shows('8', playing='playing', title='We Shall Meet Again', artist='Shane Morris', album='Drone Zone 256k MP3', elapsed=None, duration=None))
    check('a device of another plugin is not reported', hub.state('9') is None)
    lms.set(A6, mode='play')
    check('a change comes by itself', hub.shows('7', playing='playing'))
    lms.set(A6, cur=2, time=0)
    check('quotes and umlauts', hub.shows('7', title='Früh "am" Morgen'))
    lms.split = 7
    lms.set(A6, cur=1)
    check('a message in many small pieces', hub.shows('7', title='Mind'))
    lms.split = 0

    print('Keys')
    check('Pause', after(lambda: send('Pause')) == [(A6, ['pause', '1'])])
    check('PlayPause plays what is paused', after(lambda: send('PlayPause')) == [(A6, ['play'])])
    check('twice at once: pause, and play again', after(lambda: (send('PlayPause'), send('PlayPause')), 1) == [(A6, ['pause', '1']), (A6, ['play'])])
    check('Next', after(lambda: send('Next')) == [(A6, ['playlist', 'index', '+1'])])
    lms.set(A6, time=60)
    check('Previous late in a track goes to its start', after(lambda: send('Previous')) == [(A6, ['playlist', 'index', '+0'])])
    check('Previous early in a track goes back', after(lambda: send('Previous')) == [(A6, ['playlist', 'index', '-1'])])
    lms.set(A6, time=0, more={'time': 8.1e-06})
    time.sleep(.2)
    check('a track that has just begun, its time as 8.1e-06: Previous goes back', after(lambda: send('Previous')) == [(A6, ['playlist', 'index', '-1'])])
    lms.set(A6, more={})
    check('Stop', after(lambda: send('Stop')) == [(A6, ['stop'])])
    send('Play')
    time.sleep(.4)
    check('Rewind tapped is Previous', after(lambda: send('Rewind')) == [(A6, ['playlist', 'index', '-1'])])

    lms.set(A6, time=60)
    got = after(lambda: hold('FastForward'))
    check('held: only seeks, 30 s in all', got and all(c[0] == 'time' and c[1][0] == '+' for _, c in got) and sum(int(c[1]) for _, c in got) == 30)
    check('SeekBack with its own step', after(lambda: send('SeekBack', seek_step=25)) == [(A6, ['time', '-25'])])
    a = send('SeekForward', want='WiiM "BR"')
    check('radio cannot seek, and says so', not a['ok'] and 'cannot seek' in a['reason'])
    check('Shuffle goes round: songs, albums, off', after(lambda: [send('ShuffleToggle') for _ in range(3)], 1) == [(A6, ['playlist', 'shuffle', x]) for x in '120'])
    check('Repeat goes round: all, one, off', after(lambda: [send('RepeatToggle') for _ in range(3)], 1) == [(A6, ['playlist', 'repeat', x]) for x in '210'])
    check('a held key acts once', after(lambda: [send('Next', x) for x in ('press', 'repeat', 'repeat', 'release')]) == [(A6, ['playlist', 'index', '+1'])])
    check('a repeat that waited too long is dropped', after(lambda: p.send('SeekForward', 'repeat', ts=1, host='127.0.0.1', port=LMS_PORT, player='DMP-A6')) == [])
    check('PowerOff pauses, and turns nothing off', after(lambda: send('PowerOff')) == [(A6, ['pause', '1'])])
    check('PowerOff again does nothing', after(lambda: send('PowerOff')) == [])
    a = send('Play', want='Marantz')
    check('Play with an empty queue is refused', not a['ok'] and 'empty' in a['reason'])
    a = send('Play', want='Attic')
    check('a player that is not there', not a['ok'] and 'no such player' in a['reason'])
    check('ending its activity is fine', send('PowerOff', want='Attic')['ok'])
    check('an unknown command is refused', not send('VolumeUp')['ok'] and not send('Mute')['ok'] and not send('PowerOn')['ok'])
    lms.players[BR]['queue'][0]['buttons'] = {'rew': 0}
    lms.changed(BR)
    time.sleep(.2)
    check('a station that cannot go back', not send('Previous', want='WiiM "BR"')['ok'])
    check('a player by its id', after(lambda: send('Pause', want=BR.upper())) == [(BR, ['pause', '1'])])

    print('Check button')
    p.clear_status()
    p.send('', 'start_pair')
    s = p.status(6)
    check('all players found', s and s['ok'] and '2 players' in s['message'] and '9.1.1' in s['message'])
    hub.devices = [hub.device('7', 'Attic')]
    p.clear_status()
    p.send('', 'start_pair')
    s = p.status(6)
    check('a wrong name: it lists what there is', s and not s['ok'] and 'Attic' in s['message'] and 'DMP-A6' in s['message'] and 'WiiM "BR"' in s['message'])
    hub.devices = [hub.device('7', 'dmp-a6'), hub.device('8', 'WiiM "BR"')]
    time.sleep(4)  # the Hub's list is read again, and reported
    hub.shows('7', available=True)

if PART in ('', 'app'):
    hub.shows('7', available=True)
    print('App: what plays, players')
    check('with no activity and two devices: no player', app('now', seq=-1).get('pid') is None)
    hub.activity = '1'
    time.sleep(1.1)
    d = app('now', seq=-1)
    check('the running activity\'s player', d['pid'] == A6 and d['player'] == 'DMP-A6' and d['keys'] == 1)
    check('its queue, shuffle and repeat', (d['pos'], d['tracks'], d['shuffle'], d['repeat'], d['len']) == (lms.players[A6]['cur'] + 1, 4, 0, 0, 221))
    e = app('now', seq=d['seq'])
    check('nothing new: only the time', set(e) == {'seq', 'clock', 'at'})
    d = app('players', seq=-1)
    check('the players, the chosen one first', [x['n'] for x in d['players']] == ['DMP-A6', 'Marantz', 'WiiM "BR"'] and d['pick'] == A6)
    check('and nothing when nothing changed', app('players', seq=d['seq']) == {'seq': d['seq']})
    check('Repeat from the app: one', after(lambda: app('set', repeat=2)) == [(A6, ['playlist', 'repeat', '1'])])
    check('Shuffle from the app: albums', after(lambda: app('set', shuffle=2)) == [(A6, ['playlist', 'shuffle', '2'])])
    check('pick another one', app('pick', id=DEN) == {'done': 1} and app('now', seq=-1)['pid'] == DEN)
    lms.set(DEN, queue=FEAR, mode='play')
    time.sleep(.3)
    check('the activity\'s keys go there now', after(lambda: send('Next')) == [(DEN, ['playlist', 'index', '+1'])])
    check('the other device keeps its own', after(lambda: send('Play', want='WiiM "BR"')) == [(BR, ['play'])])
    lms.set(A6, mode='play')
    time.sleep(.3)
    check('PowerOff pauses both, and the choice ends', sorted(after(lambda: send('PowerOff'), 1)) == [(A6, ['pause', '1']), (DEN, ['pause', '1'])] and app('now', seq=-1)['pid'] == A6)
    app('pick', id=DEN)
    hub.activity = '2'
    time.sleep(1.1)
    check('another activity: its own player', app('now', seq=-1)['pid'] == BR)
    hub.activity = '1'
    time.sleep(1.1)
    check('and the old choice is over', app('now', seq=-1)['pid'] == A6)

    print('App: lists')

    d = go('favorites')
    check('favorites', (d['title'], d['level'], d['act'], d['count'], d['at']) == ('Favorites', 0, 0, 6, 0) and [(x['t'], x['h']) for x in d['items'][:3]] == [('Drone Zone', 'm'), ('Folder', 'l'), ('An Album', 'm')])
    e = app('page', h='favorites', player=A6, at=len(d['items']), n=6)
    kinds = {x['t']: x['h'] for x in d['items'] + e['items']}
    check('what wants typing, and a text, cannot be picked', kinds['Search'] == kinds['Set your password'] == 'x' and kinds['Main Mix'] == 'l')
    got = after(lambda: globals().update(d=go('favorites', 'Drone Zone')))
    check('a favorite asks first', got == [] and d['act'] == 1 and d['level'] == 1 and d['title'] == 'Drone Zone'
          and [x['t'] for x in d['items']] == ['Play Now', 'Play Next', 'Add to Queue'])
    check('Play Now plays it on the player', after(lambda: app('open', h='favorites', player=A6, key='x:play', at=0, n=6)) == [(A6, ['favorites', 'playlist', 'play', 'item_id:c57d98f0.0'])])
    check('Play Next', after(lambda: app('open', h='favorites', player=A6, key='x:next', at=0, n=6)) == [(A6, ['favorites', 'playlist', 'insert', 'item_id:c57d98f0.0'])])
    d = app('open', h='favorites', player=A6, back=1, at=2, n=6)
    check('back to the list, at its row', d['title'] == 'Favorites' and d['level'] == 0 and d['at'] == 2 and d['items'][0]['t'] == 'An Album')
    check('back at the top stays there', app('open', h='favorites', player=A6, back=1, at=0, n=6)['level'] == 0)
    d = go('favorites', 'Folder')
    check('a folder opens', d['level'] == 1 and d['title'] == 'Folder' and d['items'][0]['k'] == 'i:c57d98f0.1.0')
    d = go('favorites', 'An Album', 'Open')
    check('an item with its own rows', d['level'] == 2 and d['items'][0]['k'] == 'i:c57d98f0.2.0')
    d = go('radios')
    check('radios', [(x['t'], x['h']) for x in d['items']] == [('SomaFM', 'l'), ('Search TuneIn', 'x')])
    go('radios', 'SomaFM', 'Drone Zone')
    check('a station of a plugin', after(lambda: app('open', h='radios', player=A6, key='x:add', at=0, n=6)) == [(A6, ['somafm', 'playlist', 'add', 'item_id:c57d98f0.0'])])
    check('apps', go('apps')['title'] == 'Apps')
    d = go('playlists', 'Road Trip')
    check('a playlist: actions and its tracks', [x['t'] for x in d['items']] == ['Play Now', 'Play Next', 'Add to Queue', 'Tracks'])
    check('played', after(lambda: app('open', h='playlists', player=A6, key='x:play', at=0, n=6)) == [(A6, ['playlistcontrol', 'cmd:load', 'playlist_id:274348'])])
    d = go('playlists', 'Road Trip', 'Tracks')
    check('its tracks', d['title'] == 'Road Trip' and d['items'][2]['t'] == 'Früh "am" Morgen' and d['items'][2]['h'] == 'm')
    go('playlists', 'Road Trip', 'Tracks', 'Mind')
    check('a track added', after(lambda: app('open', h='playlists', player=A6, key='x:add', at=0, n=6)) == [(A6, ['playlistcontrol', 'cmd:add', 'track_id:2'])])
    d = go('albums')
    check('thousands of albums, a page at a time', d['count'] == 5131 and d['items'][0] == {'k': 'a:100', 't': 'Album 0000 x', 's': 'Artist "0"', 'h': 'm'})
    bad = 0
    for at in list(range(0, 60, 5)) + [5125, 5130]:
        e = app('page', h='albums', player=A6, at=at, n=6)
        bad += not (e['at'] == at and e['items'] and e['items'][0]['k'] == 'a:%d' % (100 + at))
    check('every page begins where it was asked to', bad == 0)
    go('artists', 'Talking Heads')
    check('an artist\'s albums only', lms.rpc[-1][2][0] == 'albums' and 'artist_id:7' in lms.rpc[-1][2])
    d = go('artists', 'Talking Heads', 'Album 0001 x', 'Tracks')
    check('down to the tracks', d['level'] == 3 and lms.rpc[-1][2][:1] == ['titles'] and 'album_id:101' in lms.rpc[-1][2])
    d = go('queue')
    check('the queue', d['title'] == 'Queue' and d['count'] == 4 and d['items'][1] == {'k': 'q:1', 't': 'Mind', 's': 'Talking Heads', 'h': 'a'})
    title = d['items'][3]['t']
    pick = lambda **k: app('open', h='queue', player=A6, at=0, n=6, **k)
    check('a track of the queue', after(lambda: pick(key='q:3', t=title)) == [(A6, ['playlist', 'index', '3'])])
    n, q = len(lms.got()), lms.players[A6]['queue']
    lms.players[A6].update(queue=q[1:], cur=0)
    check('a track that moved up is not taken for the one that was there', pick(key='q:1', t='Mind') == 'The queue has changed')
    check('a place that is gone', pick(key='q:3', t=title) == 'The queue has changed')
    lms.players[A6]['queue'] = q
    check('a pick without the title', pick(key='q:1') == 'The queue has changed')
    check('none of these jumped', len(lms.got()) == n)
    check('a key of the queue that is none', after(lambda: app('open', h='queue', player=A6, key='q:+1', at=0, n=6)) == [])
    n = len(lms.got())
    check('a list was open for another player', 'player' in app('open', h='queue', player=BR, key='q:1', at=0, n=6))
    go('albums', 'Album 0000 x')
    check('another remote has its own place', app('open', 2, h='albums', player=A6, key='x:play', at=0, n=6) == 'Open the list again')
    check('a list that is not open', app('open', h='favorites', player=A6, key='x:play', at=0, n=6) == 'Open the list again')
    check('an action where there is none', isinstance((go('albums'), app('open', h='albums', player=A6, key='x:play', at=0, n=6))[1], str))
    check('a list there is not', app('open', h='settings', player=A6, at=0, n=6) == 'no such list')
    check('none of these started music', len(lms.got()) == n)
    lms.lag['albums'] = 5
    t = time.time()
    check('a slow list is given up in time', 'slow' in app('open', h='albums', player=A6, at=0, n=6) and time.time() - t < 4.6)
    lms.lag['albums'] = 2
    threading.Thread(target=lambda: app('open', h='albums', player=A6, at=0, n=6)).start()
    time.sleep(.3)
    t = time.time()
    check('a key does not wait for a slow list', after(lambda: p.send('Pause', host='127.0.0.1', port=LMS_PORT, player='DMP-A6'), .3) == [(A6, ['pause', '1'])])
    time.sleep(2.5)
    lms.lag = {}

    print('App: covers')

    lms.paths.clear()
    c = cover(img())
    check('a cover of the library', isinstance(c, bytes) and len(c) > 300 and re.fullmatch(r'/music/7e6a77\w\w/cover_92x92_o\.jpg', lms.paths[0]))
    check('fetched once for all its parts', len(lms.paths) == 1)
    for name, more, path in (('through the server\'s proxy', {'artwork_url': '/imageproxy/https%3A%2F%2Fx.example%2Fa.png/image.png'}, '/imageproxy/https%3A%2F%2Fx.example%2Fa.png/image_92x92_o.jpg'),
                             ('from the internet', {'artwork_url': 'https://x.example/a b?c=1&d=2'}, '/imageproxy/https%3A%2F%2Fx.example%2Fa%20b%3Fc%3D1%26d%3D2/image_92x92_o.jpg'),
                             ('a plugin\'s own', {'artwork_url': 'plugins/RadioParadise/html/icon.png'}, '/plugins/RadioParadise/html/icon_92x92_o.png')):
        lms.paths.clear()
        lms.set(A6, queue=[{**STATION, **more}], cur=0)
        time.sleep(.3)
        c = cover(img())
        check('a picture ' + name, isinstance(c, bytes) and lms.paths == [path])
    lms.set(A6, queue=[{**STATION, 'artwork_url': 'https://x.example/' + 'a' * 900, 'coverid': ''}])
    time.sleep(.3)
    check('an address that is too long is no picture', img() == '')
    lms.set(A6, queue=[{**STATION, 'artwork_url': 'none.svg'}])
    time.sleep(.3)
    check('a picture the server does not have', 'no such picture' in str(cover(img())))
    check('a key that is not one', 'no such picture' in str(app('cover', key='x', size=92, at=0)))
    p.clear_status()
    n_id += 1
    p.send('app', 'start_pair', ask='nothing', id='c%d' % n_id, app='lyrion', slot=1, params={'action': 'start_pair', 'host': '127.0.0.9'})
    r = reply(6)
    check('an app never starts pairing', r and not r['ok'] and not p.status(1))
    long = '\u0416"' * 60
    lms.set(A6, queue=[track(5, long, long, long)], cur=0)
    time.sleep(.3)
    app('now', seq=-1)
    check('no answer is longer than the radio likes', max(size) <= 440)

if PART in ('', 'outages'):
    hub.activity = '1'
    hub.shows('7', available=True)
    print('Players that come and go')
    lms.set(A6, queue=FEAR, cur=0, mode='play')
    lms.players[A6]['connected'] = 0
    lms.changed()
    check('one that is off is not available', hub.shows('7', available=False, title=None))
    check('the app hears its name', app('now', seq=-1).get('want') == 'dmp-a6')
    hub.devices[0]['config']['player'] = A6.upper()
    check('not its id, when the device has that', wait_for(lambda: app('now', seq=-1).get('want') == 'Lyrion', 6))
    hub.devices[0]['config']['player'] = 'dmp-a6'
    time.sleep(3)
    a = send('Play')
    check('a key says why', not a['ok'] and 'is it on' in a['reason'])
    lms.players[A6]['connected'] = 1
    lms.changed()
    check('it is back, with its state', hub.shows('7', available=True, title='I Zimbra'))
    kept = lms.players.pop(A6)
    lms.changed()
    check('gone from the server', hub.shows('7', available=False))
    lms.players[A6] = kept
    lms.changed()
    check('and back', hub.shows('7', available=True, title='I Zimbra'))
    app('pick', id=DEN)
    gone = lms.players.pop(DEN)
    lms.changed()
    time.sleep(.3)
    check('a chosen player that goes is no choice any more', app('now', seq=-1)['pid'] == A6)
    lms.players[DEN] = gone
    lms.changed()

    print('Outages')
    n = len(hub.reports)
    lms.drop()
    check('a short one: connected again', wait_for(lambda: lms.streams, 4))
    time.sleep(2.5)
    check('and the Hub does not hear of it', all(x['available'] for _, r in hub.reports[n:] for x in r['states'] if x['device'] == '7'))
    lms.dead = True
    n = len(lms.posts)
    check('a server gone silent: connected anew', wait_for(lambda: len([m for m in lms.posts[n:] if m[0]['channel'] == '/meta/handshake']) > 0, 9))
    lms.dead = False
    hub.shows('7', available=True)
    lms.stop()
    got = after(lambda: p.send('Next', host='127.0.0.1', port=LMS_PORT, player='DMP-A6'), .5)
    lms.open()
    check('a key pressed meanwhile comes through', got == [] and wait_for(lambda: lms.got() and lms.got()[-1] == (A6, ['playlist', 'index', '+1']), 3))
    lms.stop()
    check('a long one: not available', hub.shows('7', timeout=9, available=False))
    a = send('Next')
    check('a key says so', not a['ok'] and 'not connected' in a['reason'])
    check('and the app too', 'not connected' in app('now', seq=-1))
    n = len(lms.got())
    time.sleep(3)
    lms.open()
    check('back again', hub.shows('7', timeout=9, available=True))
    check('nothing old comes out late', len(lms.got()) == n)
    lms.code = 401
    lms.drop()
    p.clear_status()
    p.send('', 'start_pair')
    s = p.status(6)
    check('a server with a password: it says so', s and not s['ok'] and 'password' in s['message'])
    lms.code = 200
    hub.devices = [hub.device('7', 'dmp-a6', host='no.such.name')]
    p.clear_status()
    p.send('', 'start_pair')
    s = p.status(6)
    check('a name that cannot be looked up', s and not s['ok'] and 'IP address' in s['message'])

print('Never')
used = {c[0] for _, c in lms.got()} | {c[1] for _, c in lms.got() if c[0] == 'playlist'}
check('no volume, mute, power, sync or setting in this whole test', not used & {'mixer', 'power', 'sync', 'pref', 'playerpref', 'button', 'ir', 'sleep'})
check('it stops when told to', p.stop() == 0)
print('%d failed' % len(failures))
sys.exit(1 if failures else 0)
