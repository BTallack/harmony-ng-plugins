#!/usr/bin/env python3
"""music-assistant against a fake server and a fake Hub (its device list on 127.0.0.1:18090 and its
report socket). The plugin is built with -DHUB_API_PORT=18090 -DINVENTORY_MS=1500
-DSTATE_HEARTBEAT_MS=3000 -DRETRY_MS=500 -DJOB_TTL_MS=2500 -DRESULT_TIMEOUT_MS=1500, and with a name
lookup that hangs (scripts/slow_resolve.h).
Usage: test_fake_ma.py <bin> <work>"""
import http.server, json, os, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = os.path.abspath(sys.argv[1]), '.'
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])  # a socket path has room for 107 bytes: relative ones always fit
TOKEN = 'tok"en-SECRET\\1'
HUB_PORT, MA_PORT = 18090, 18095


class Player(dict):
    def __init__(self, pid, name, volume=30):
        # decoys before the real keys: the same names occur deeper in a real player
        super().__init__(device_info={'name': 'decoy', 'volume_level': 99, 'player_id': 'decoy'},
                         source_list=[{'id': 'x', 'playback_state': 'playing', 'available': False}],
                         group_members=['volume_level', 'player_id'],
                         player_id=pid, name=name, available=True, powered=None, playback_state='paused',
                         volume_level=volume, volume_muted=False, group_volume=50, group_volume_muted=None,
                         current_media={'title': 'a "volume_level": 77', 'volume_level': 88})


class MA:
    def __init__(self):
        self.players = {p['player_id']: p for p in (Player('RINCON_A', 'Living Room'), Player('up_b', 'Kitchen "2"', 10))}
        self.cmds, self.auths = [], []
        self.volume_delay, self.auth_error, self.token = 0, None, TOKEN
        self.no_mute = False
        self.srv = FakeWsServer(MA_PORT, WORK, tls=False, on_open=self.hello, on_text=self.text)

    def hello(self, c):
        c.ok = False
        c.send({'server_id': 'x', 'server_version': '2.11.1', 'schema_version': 133})

    def event(self, pid, name='player_updated'):
        for c in self.srv.open_conns():
            if c.ok:
                c.send({'event': name, 'object_id': pid, 'data': self.players.get(pid)})

    def text(self, c, text):
        if getattr(c, 'dead', False):
            return
        m = json.loads(text)
        cmd, args, mid = m['command'], m['args'], m['message_id']

        def result(r):
            c.send({'message_id': mid, 'result': r, 'partial': False})

        def error(code, details):
            c.send({'message_id': mid, 'error_code': code, 'details': details})
        if cmd == 'auth':
            self.auths.append(time.time())
            if self.auth_error:
                return error(*self.auth_error)
            if args['token'] != self.token:
                return error(23, 'Invalid or expired token')
            c.ok = True
            return result({'authenticated': True, 'user': {'name': 'x'}})
        if not c.ok:
            return error(20, 'Authentication required')
        self.cmds.append((time.time(), cmd, args))
        if cmd == 'players/get_by_name':
            return result(next((p for p in self.players.values() if p['name'].lower() == args['name'].lower()), None))
        if cmd == 'players/get':
            return result(self.players.get(args['player_id']))
        p = self.players[args['player_id']]
        if cmd == 'players/cmd/volume_set':
            def later():
                time.sleep(self.volume_delay)
                p['volume_level'] = args['volume_level']
                self.event(p['player_id'])
                result(None)
            threading.Thread(target=later, daemon=True).start()
            return
        if cmd in ('players/cmd/play', 'players/cmd/pause'):
            p['playback_state'] = 'playing' if cmd.endswith('play') else 'paused'
            self.event(p['player_id'])
        if cmd == 'players/cmd/volume_mute' and self.no_mute:
            return error(999, 'this player cannot be muted')
        if cmd == 'players/cmd/volume_mute':
            p['volume_muted'] = args['muted']
            self.event(p['player_id'])
        result(None)

    def got(self, cmd):
        return [a for _, c, a in self.cmds if c == 'players/cmd/' + cmd]


def dev(i, player='living room', source='plugin', **cfg):
    d = {'id': i, 'name': 'MA', 'plugin': 'music-assistant',
         'config': dict({'host': '127.0.0.1', 'port': MA_PORT, 'token': TOKEN, 'player': player}, **cfg),
         'commands': [{'name': 'C%d' % n, 'keyCode': 'PLUGIN:music-assistant:}]"'} for n in range(50)]}
    if source:
        d['stateSource'] = source
    if i == '9':  # its config before its own fields, with keys of the same names
        d = dict({'config': dict({'id': 'wrong', 'plugin': 'wrong', 'stateSource': 'wrong'}, **d.pop('config'))}, **d)
    return d


devices = []


MEDIA = [None]  # the Hub has the capability device_state_media; None: it is still starting


class Hub(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/status' and MEDIA[0] is None:
            return self.send_error(503)
        body = json.dumps({'capabilities': ['device_state'] + ['device_state_media'] * MEDIA[0]} if self.path == '/api/status'
                          else {'devices': devices}).encode()
        self.send_response(200)
        if self.request_version == 'HTTP/1.1':  # a Hub that chunks for who can read it
            self.send_header('Transfer-Encoding', 'chunked')
            body = b''.join(b'%x\r\n%s\r\n' % (len(body[i:i + 7]), body[i:i + 7]) for i in range(0, len(body), 7)) + b'0\r\n\r\n'
        else:
            self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), Hub).serve_forever, daemon=True).start()
hub_sock = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_sock):
    os.unlink(hub_sock)
rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
rx.bind(hub_sock)
reports, report_at, replies = [], [], {}


def listen():
    while True:
        d = json.loads(rx.recv(8192))
        if 'id' in d:
            replies.setdefault(d['id'], []).append(d)
            continue
        reports.append(d)
        report_at.append(time.time())


threading.Thread(target=listen, daemon=True).start()


def state(i, **want):
    for d in reports[-1]['states'] if reports else []:
        if d['device'] == i:
            return all(d.get(k) == v for k, v in want.items())
    return False


ma = MA()
p = Plugin(BIN, WORK, 'music-assistant', {'HARMONY_HUB_SOCKET': hub_sock})


def key(command, action='tap', cfg=None, **f):
    p.send(command, action, config=dict({'host': '127.0.0.1', 'port': MA_PORT, 'token': TOKEN,
                                         'player': 'living room'}, **(cfg or {})), **f)


def answer(command, action='tap', ok=True, reason='', cfg=None):
    """The plugin's one answer to a command with an id is this one"""
    answer.n += 1
    i = 'r%d' % answer.n
    key(command, action, cfg, id=i)
    wait_for(lambda: i in replies)
    time.sleep(0.05)
    got = replies.get(i, [])
    return len(got) == 1 and got[0]['ok'] is ok and reason in got[0].get('reason', '') and bool(got[0].get('reason')) != ok


answer.n = 0


def pair():
    p.clear_status()
    p.send('pair', 'start_pair')
    return p.status(8) or {}


print('[*] set up')
time.sleep(0.5)
check('no device: no connection', not ma.auths)
check('Check connection before the device is saved says so', 'Save the device' in pair().get('message', ''))
devices[:] = [dev('8'), dev('9', 'up_b', group_volume=True), dev('10', source=None)]
check('signs in once the Hub has a device', wait_for(lambda: ma.auths, 4))
check('reports the player from its own keys, not deeper ones',
      wait_for(lambda: state('8', available=True, power='on', playing='paused', volume=0.30, muted=False, app=None), 5))
check('a player by ID, with its group volume', wait_for(lambda: state('9', available=True, volume=0.50, muted=None), 5))
check('a device without State source is not reported', not state('10'))
s = pair()
check('Check connection finds the players', s.get('ok') and '2 players found' in s['message'])
was = devices[:]
devices[:] = [dev('8'), dev('9', 'Kitchn')]
s = pair()
check('Check connection names a player that is missing, though another was found',
      s.get('ok') is False and "no player 'Kitchn'" in s['message'])
devices[:] = [dev('8'), dev('9', 'up_b', token='other')]
s = pair()
check('Check connection says when a device has another server or token', s.get('ok') is False and 'same server' in s['message'])
devices[:] = was
s = pair()
check('a corrected name counts, the wrong one is forgotten', s.get('ok') and '2 players found' in s['message'])

print('[*] commands')
for k, c in (('Play', 'play'), ('Pause', 'pause'), ('PlayPause', 'play_pause'), ('Stop', 'stop'), ('Next', 'next'),
             ('Previous', 'previous')):
    n = len(ma.got(c))
    key(k, 'press')
    key(k, 'repeat')
    key(k, 'release')
    check('%s once per button' % k, wait_for(lambda: len(ma.got(c)) > n) and (time.sleep(0.15), len(ma.got(c)) == n + 1)[1])
check('commands name the player by its ID', ma.got('play')[-1] == {'player_id': 'RINCON_A'})
key('Play')
check('the Hub sees it play', wait_for(lambda: state('8', playing='playing'), 4))
n = len(ma.got('pause'))
key('PowerOff')
check('PowerOff pauses what plays', wait_for(lambda: len(ma.got('pause')) == n + 1))
ma.players['RINCON_A']['playback_state'] = 'idle'
ma.event('RINCON_A')
check('let go after a long pause: idle', wait_for(lambda: state('8', playing='idle'), 4))
key('PowerOff')
time.sleep(0.3)
check('PowerOff leaves an idle player alone', len(ma.got('pause')) == n + 1)
n = len(ma.got('play'))
key('Play')
check('Play resumes an idle player', wait_for(lambda: len(ma.got('play')) == n + 1))
wait_for(lambda: state('8', playing='playing'), 4)
event, ma.event = ma.event, lambda *a: None  # a speaker that needs seconds to start
ma.players['RINCON_A']['playback_state'] = 'idle'
event('RINCON_A')
time.sleep(0.2)
n = len(ma.got('pause'))
key('Play')
key('PowerOff')
check('PowerOff just after Play pauses, though the server has not said it plays', wait_for(lambda: len(ma.got('pause')) == n + 1))
ma.event = event
key('MuteToggle')
check('mute', wait_for(lambda: ma.got('volume_mute')[-1:] == [{'player_id': 'RINCON_A', 'muted': True}]))
check('the Hub sees the mute', wait_for(lambda: state('8', muted=True), 4))
key('MuteToggle')
check('unmute', wait_for(lambda: ma.got('volume_mute')[-1]['muted'] is False))
wait_for(lambda: state('8', muted=False), 4)
ma.no_mute = True
key('MuteOn')
time.sleep(4.5)
check('a mute the server refused is not shown', state('8', muted=False))
n = len(ma.got('volume_mute'))
key('MuteToggle')
check('and the next toggle mutes', wait_for(lambda: len(ma.got('volume_mute')) == n + 1) and ma.got('volume_mute')[-1]['muted'])
ma.no_mute = False
time.sleep(0.3)
key('MuteOn', cfg={'player': 'up_b', 'group_volume': True})
check('mute of the group', wait_for(lambda: ma.got('group_volume_mute') == [{'player_id': 'up_b', 'muted': True}]))

print('[*] answers')
n = len(replies)
key('MuteOff')
time.sleep(0.2)
check('no answer to a command without an id', len(replies) == n)
for k in ('Next', 'SetVolume', 'VolumeUp', 'SeekForward', 'MuteOff', 'PowerOff', 'Rewind'):
    check('%s is accepted' % k, answer(k))
check('so are press, repeat and release', all(answer('FastForward', a) for a in ('press', 'repeat', 'release')))
check('an unknown command is refused', answer('Dance', ok=False, reason='unknown command'))
for k in ('host', 'token', 'player'):
    check('a device without its %s is refused' % k, answer('Play', ok=False, reason='needs a server', cfg={k: ''}))
ma.players['RINCON_A'].update(volume_level=30, volume_muted=False)
ma.event('RINCON_A')
time.sleep(3.2)  # the volume steps start from the player's volume again
ma.cmds.clear()

print('[*] volume')
ma.volume_delay = 0.4
key('VolumeUp', 'press')
for _ in range(9):
    time.sleep(0.1)
    key('VolumeUp', 'repeat')
key('VolumeUp', 'release')
check('a ramp ends where the steps add up', wait_for(lambda: ma.players['RINCON_A']['volume_level'] == 50, 5))
time.sleep(0.6)
v = [a['volume_level'] for a in ma.got('volume_set')]
at = [t for t, c, _ in ma.cmds if c == 'players/cmd/volume_set']
check('it never overshoots or goes back: %s' % v, v == sorted(v) and v[-1] == 50 and v[0] == 32)
check('one volume command at a time', all(b - a >= 0.35 for a, b in zip(at, at[1:])) and len(v) < 8)
ma.volume_delay = 0
check('the Hub sees the volume', wait_for(lambda: state('8', volume=0.50), 4))
ma.players['RINCON_A']['volume_level'] = 20
ma.event('RINCON_A')
time.sleep(3.2)
key('VolumeDown')
check('starts from a volume changed elsewhere', wait_for(lambda: ma.got('volume_set')[-1]['volume_level'] == 18))
key('SetVolume', value=90, cfg={'max_volume': 40})
check('SetVolume stops at the maximum', wait_for(lambda: ma.got('volume_set')[-1]['volume_level'] == 40))
time.sleep(0.3)
key('VolumeUp', cfg={'max_volume': 25})
check('volume up never lowers a volume above the maximum', wait_for(lambda: len(ma.got('volume_set')) and ma.got('volume_set')[-1]['volume_level'] == 40)
      and (time.sleep(0.3), ma.got('volume_set')[-1]['volume_level'] == 40)[1])
key('VolumeUp', cfg={'player': 'up_b', 'group_volume': True})
check('group volume', wait_for(lambda: ma.got('group_volume') == [{'player_id': 'up_b', 'volume_level': 52}]))

print('[*] seek')
key('SeekForward', 'press')
check('seek forward', wait_for(lambda: ma.got('skip') == [{'player_id': 'RINCON_A', 'seconds': 10}]))
n = len(ma.got('previous'))
key('Rewind', 'press')
for _ in range(3):
    time.sleep(0.1)
    key('Rewind', 'repeat')
key('Rewind', 'release')
check('held Rewind seeks back', wait_for(lambda: sum(a['seconds'] for a in ma.got('skip')[1:]) == -30))
check('and does not skip', len(ma.got('previous')) == n)
key('Rewind', 'press')
key('Rewind', 'release')
check('tapped Rewind is Previous', wait_for(lambda: len(ma.got('previous')) == n + 1))

print('[*] order, while the commands wait for a sign of life')


def quiet():
    time.sleep(2.3)
    ma.cmds.clear()


quiet()
key('SeekForward')
key('Next')
time.sleep(0.6)
check('a seek before Next does not go into the new track', len(ma.got('next')) == 1 and not ma.got('skip'))
quiet()
key('Next')
key('SeekForward')
check('one after it does', wait_for(lambda: len(ma.got('next')) == 1 and len(ma.got('skip')) == 1))
quiet()
key('Play')
key('Next')
key('PowerOff')
time.sleep(0.6)
check('PowerOff ends a Play that still waits', not ma.got('play') and len(ma.got('next')) == 1 and len(ma.got('pause')) == 1)

print('[*] what plays')


def plays(raw=False, state='playing', **media):
    """The player's media: raw as UTF-8 like the real server, else with \\u escapes"""
    a = ma.players['RINCON_A']
    a.update(playback_state=state, current_media=dict({'uri': 'x', 'custom_data': {'title': 'decoy'}}, **media) if media else None)
    msg = {'event': 'player_updated', 'object_id': 'RINCON_A', 'data': a}
    for c in ma.srv.open_conns():
        c.send(json.dumps(msg, ensure_ascii=False, separators=(',', ':')) if raw else msg)


def now(i='8'):
    return next(d for d in reports[-1]['states'] if d['device'] == i)


check('a Hub that is still starting gets no song details', state('8', available=True) and 'title' not in now())
MEDIA[0] = True
plays(raw=True, title='Caf\u00e9 "\u2019 \U0001f3b5', artist='A\\B', album=None, duration=200.7, elapsed_time=42.9,
      elapsed_time_last_updated=time.time())
check('title, artist and length', wait_for(lambda: state('8', title='Caf\u00e9 "\u2019 \U0001f3b5', artist='A\\B', album=None, duration=200), 5))
check('the position: %s' % now()['elapsed'], 42 <= now()['elapsed'] <= 46)
was, n = now()['elapsed'], len(reports)
check('it goes on by itself', wait_for(lambda: len(reports) > n and now()['elapsed'] - was in (2, 3, 4), 5))
plays(title='T', elapsed_time=10, elapsed_time_last_updated=time.time() - 30, duration=200)
check('a position from a while ago is brought up to date', wait_for(lambda: state('8', title='T') and 40 <= now()['elapsed'] <= 44, 5))
time.sleep(2.1)
n = len(reports)
plays(title='T', elapsed_time=120, elapsed_time_last_updated=time.time(), duration=200)
check('a seek is told at once', wait_for(lambda: len(reports) > n, 1) and now()['elapsed'] >= 120)
plays(title='T', elapsed_time=195, elapsed_time_last_updated=time.time() - 60, duration=200)
check('never past the end', wait_for(lambda: state('8', elapsed=200), 5))
plays(title='T', elapsed_time=195, elapsed_time_last_updated=time.time() + 60, duration=200)
check('a server clock that is ahead', wait_for(lambda: 195 <= (now()['elapsed'] or 0) <= 197, 5))
plays(title='T', elapsed_time=50, elapsed_time_last_updated=time.time() + 3600, duration=200)
wait_for(lambda: 50 <= (now()['elapsed'] or 0) <= 52, 5)
was, n = now()['elapsed'], len(reports)
plays(title='T', elapsed_time=50, elapsed_time_last_updated=ma.players['RINCON_A']['current_media']['elapsed_time_last_updated'], duration=200)
check('it goes on all the same', wait_for(lambda: len(reports) > n and now()['elapsed'] - was in (2, 3, 4), 5))
plays(state='paused', title='T', elapsed_time=77, elapsed_time_last_updated=time.time() - 60, duration=200)
check('paused: the position stays', wait_for(lambda: state('8', playing='paused', title='T', elapsed=77), 5))
held = dict(title='T', elapsed_time=77, elapsed_time_last_updated=ma.players['RINCON_A']['current_media']['elapsed_time_last_updated'], duration=200)
plays(**held)
check('resumed, the position not sent anew: the pause does not count', wait_for(lambda: state('8', playing='playing'), 5) and 77 <= now()['elapsed'] <= 80)
time.sleep(4)
plays(state='paused', **held)
check('paused, not sent anew: it does not fall back', wait_for(lambda: state('8', playing='paused'), 5) and 80 <= now()['elapsed'] <= 86)
was = now()['elapsed']
for _ in range(4):
    plays(**held)
    time.sleep(0.9)
    plays(state='paused', **held)
    time.sleep(0.1)
check('paused and resumed often, not sent anew: no time gets lost', wait_for(lambda: state('8', playing='paused') and 3 <= now()['elapsed'] - was <= 5, 5))
plays(state='paused', title='T', elapsed_time=90, elapsed_time_last_updated=time.time(), duration=200)
wait_for(lambda: state('8', playing='paused', elapsed=90), 5)
at = time.time()
time.sleep(6)
plays(title='T', elapsed_time=91.2, elapsed_time_last_updated=at, duration=200)
check('resumed with the time of the pause: it does not count either', wait_for(lambda: state('8', playing='playing'), 5) and 91 <= now()['elapsed'] <= 94)
plays(title='T', elapsed_time=30, elapsed_time_last_updated=time.time() - 20, duration=200)
check('the next position counts from its own time again', wait_for(lambda: 50 <= now()['elapsed'] <= 54, 5))
plays(title='x' * 126 + '\u00e9', artist='\x07\x9fbell\n\x7f', album='null', raw=True, duration=0, elapsed_time=None)
check('a long title is cut between characters, control characters go',
      wait_for(lambda: state('8', title='x' * 126, artist='bell', album='null', duration=None, elapsed=None), 5))
plays(title='half \ud83c pair \u00e9', artist=5, elapsed_time='1e999', duration=-4)
check('text that is not whole does not reach the Hub', wait_for(lambda: state('8', title='half pair \u00e9', artist=None, elapsed=None, duration=None), 5))
plays(title='T', artist='A')
wait_for(lambda: state('8', title='T'), 5)
plays(state='idle', title='T', artist='A', elapsed_time=5, duration=9)
check('idle: nothing plays', wait_for(lambda: state('8', playing='idle') and not now().get('title') and not now().get('elapsed'), 5))
plays(title='T', artist='A')
wait_for(lambda: state('8', title='T'), 5)
plays()
check('nothing loaded: no title', wait_for(lambda: state('8', playing='playing', title=None, artist=None), 5))
was = devices[:]
devices[:] = [dev('d%02d' % i) for i in range(16)]
plays(title='Title', artist='Artist')
check('16 devices all have their title', wait_for(lambda: len(reports[-1]['states']) == 16 and
      all(d.get('title') == 'Title' and d['artist'] == 'Artist' for d in reports[-1]['states']), 6))
plays(title='"' * 127, artist='"' * 127, album='"' * 127)
check('16 devices with long titles all keep their state', wait_for(lambda: len(reports[-1]['states']) == 16 and
      all(d['available'] and d['volume'] is not None for d in reports[-1]['states']) and
      any(d.get('title') == '"' * 127 for d in reports[-1]['states']), 6))
devices[:] = was
wait_for(lambda: len(reports[-1]['states']) == 2, 5)
plays(state='playing', title='T')

print('[*] connection')
real = ma.players['RINCON_A']
c = ma.srv.open_conns()[0]
big = json.dumps({'event': 'player_updated', 'object_id': 'RINCON_A', 'data': dict(real, available=False, x='y' * 200000)}).encode()
with c.lock:
    c.sock.sendall(bytes([0x81, 127]) + len(big).to_bytes(8, 'big') + big)
c.ping()
n = len(ma.got('next'))
key('Next')
check('a message too long to keep is skipped, the connection goes on', wait_for(lambda: len(ma.got('next')) == n + 1))
check('and changed nothing', not p.logged('closed') and state('8', available=True))
n, looks = len(ma.got('next')), len([1 for _, c, _ in ma.cmds if c == 'players/get_by_name'])
ma.srv.open_conns()[0].close()
time.sleep(0.1)
key('Next')
check('a key pressed while the connection is down arrives', wait_for(lambda: len(ma.got('next')) == n + 1, 4))
time.sleep(0.4)
check('once, after a new lookup', len(ma.got('next')) == n + 1 and
      len([1 for _, c, _ in ma.cmds if c == 'players/get_by_name']) > looks)

wait_for(lambda: state('8', available=True), 4)
time.sleep(0.6)
seen = len(reports)
ma.auth_error = (17, 'Starting up')
ma.srv.open_conns()[0].close()
time.sleep(1.6)
ma.auth_error = None
time.sleep(4.5)
check('the Hub never sees the player away in an outage of 2 s',
      all(d['available'] for r in reports[seen:] for d in r['states'] if d['device'] == '8') and len(reports) > seen
      and len(ma.srv.open_conns()) == 1)


def cut_off():  # the Hub moved from Wi-Fi to Ethernet: the old connection takes writes, nothing arrives or comes
    for c in ma.srv.open_conns():
        c.dead, c.ok, c._frame = True, False, lambda *a: None
    time.sleep(2.2)


cut_off()
n = len(ma.got('next'))
key('Next')
check('a key on a connection that died silently arrives', wait_for(lambda: len(ma.got('next')) == n + 1, 4))
time.sleep(0.5)
check('once', len(ma.got('next')) == n + 1)
cut_off()
v = ma.players['RINCON_A']['volume_level']
key('VolumeDown')
key('VolumeDown')
check('so do volume steps', wait_for(lambda: ma.players['RINCON_A']['volume_level'] == v - 4, 4))
cut_off()
n = len(ma.got('volume_mute'))
key('MuteToggle')
check('and a mute, which the Hub then sees', wait_for(lambda: len(ma.got('volume_mute')) == n + 1, 4) and
      wait_for(lambda: state('8', available=True, muted=True), 5))
key('MuteToggle')
n = len(ma.auths)
time.sleep(2.2)
key('Next')
time.sleep(2)
check('a quiet connection that works is kept', len(ma.auths) == n)
ma.auth_error = (17, 'Starting up')
ma.srv.open_conns()[0].close()
n, v = len(ma.auths), len(ma.got('skip'))
check('a server that is not ready is tried again', wait_for(lambda: len(ma.auths) >= n + 2, 5))
check('the Hub sees it away', wait_for(lambda: state('8', available=False, power='unknown', volume=None), 8))
key('SeekForward')
check('a command that waits for the connection is accepted', answer('Next'))
check('until too many wait', [answer('Next') for _ in range(15)] == [True] * 15 and
      answer('Next', ok=False, reason='too many commands'))
check('a mute that finds no room is refused', answer('MuteOn', ok=False, reason='too many commands'))
n = len(ma.got('next'))
time.sleep(3)
ma.auth_error = None
check('and it comes back', wait_for(lambda: state('8', available=True), 20))
time.sleep(0.3)
check('keys from long before are dropped', len(ma.got('next')) == n and len(ma.got('skip')) == v)

print('[*] wrong settings')
n = len(ma.cmds)
check('the first command for an unknown player is refused', answer('Play', ok=False, reason='no such player', cfg={'player': 'Nowhere'}))
check('an unknown player is looked up by name and by ID, then logged', wait_for(lambda: p.logged("no player 'Nowhere'")))
check('and so is the next one', answer('Play', ok=False, reason='no such player', cfg={'player': 'Nowhere'}))
check('and gets no command', not [1 for _, c, _ in ma.cmds[n:] if c == 'players/cmd/play'])
ma.players['up_b']['name'] = 'Nowhere'
n = len(ma.got('next'))
check('a player that has the name by now gets the first key', answer('Next', cfg={'player': 'Nowhere'}) and
      wait_for(lambda: len(ma.got('next')) == n + 1) and ma.got('next')[-1] == {'player_id': 'up_b'})
for i in range(20):
    key('Play', cfg={'player': 'Old name %d' % i})
    time.sleep(0.05)
n = len(ma.got('play'))
key('Play')
check('20 names later the player still works', wait_for(lambda: len(ma.got('play')) == n + 1) and not p.logged('more than'))
ma.token = 'another'
ma.srv.open_conns()[0].close()
check('a refused token is logged', wait_for(lambda: p.logged('refused the token'), 5))
n = len(ma.auths)
key('Play')
time.sleep(2)
check('and not tried again', len(ma.auths) == n)
check('its commands are refused', answer('Play', ok=False, reason='refused the token'))
s = pair()
check('Check connection says so', s.get('ok') is False and 'refused the token' in s['message'])
ma.token = 'new'
devices[:] = [dev('8', token='new')]
s = pair()
check('a new token counts at once', s.get('ok') and 'found' in s['message'])
devices[:] = []
check('the last device gone: the connection closes', wait_for(lambda: not ma.srv.open_conns(), 5))

key('Play', cfg={'host': 'slow.test'})
time.sleep(1.2)
t = time.time()
check('a name lookup that hangs does not hold up the keys', answer('Next', cfg={'host': 'slow.test'}) and time.time() - t < 1)
devices[:] = [dev('8', host='slow.test')]
s = pair()
check('Check connection says that the name is the problem', s.get('ok') is False and "'slow.test'" in s['message'] and 'IP address' in s['message'])

gap = min(b - a for a, b in zip(report_at, report_at[1:]))
check('reports keep well under the Hub\'s limit of one per second: %.2f s' % gap, gap > 1.8)

print('[*] secrets')
p.log.flush()
text = open(p.log_path).read() + open(p.status_path).read()
check('the token is never logged', 'SECRET' not in text)
check('stops on SIGTERM', p.stop() == 0)

print('[*] a Hub before 4.1')
MEDIA[0] = False
devices[:] = [dev('8', token='new')]
plays(title='T', artist='A', elapsed_time=5, duration=9)
seen = len(reports)
p = Plugin(BIN, WORK, 'music-assistant', {'HARMONY_HUB_SOCKET': hub_sock})
check('gets the player', wait_for(lambda: len(reports) > seen and state('8', available=True, playing='playing'), 6))
time.sleep(2.5)
check('and never the song details', all(not {'title', 'artist', 'album', 'elapsed', 'duration'} & set(d)
                                        for r in reports[seen:] for d in r['states']))
p.stop()
if failures:
    sys.exit('[-] %d failed: %s' % (len(failures), ', '.join(failures)))
print('[+] music-assistant: all passed')
