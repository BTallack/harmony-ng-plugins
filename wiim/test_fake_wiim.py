#!/usr/bin/env python3
"""wiim against a fake WiiM (LinkPlay HTTP API over TLS, kept alive as lighttpd does) and a fake
Hub (its device list and status on 127.0.0.1:18089, and its report socket). The plugin is built with
-DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DSTATE_POLL_MS=700 -DHEARTBEAT_MS=4000
-DOFFLINE_POLL_MS=5000 -DOFFLINE_FAST_MS=1000 -DRETRY_MS=300 -DWIIM_TIMEOUT_MS=800 -DSOURCE_GAP_MS=1000
-DFAIL_FAST_MS=1500 -include scripts/slow_resolve.h -DPLG_RESOLVE=slow_resolve (every name lookup hangs).
Usage: test_fake_wiim.py <bin> <work>"""
import http.server, json, os, socket, ssl, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, make_cert, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT = 18089
os.makedirs(WORK, exist_ok=True)


class Wiim:
    def __init__(self, tls=True):
        self.calls, self.conns = [], 0
        self.vol, self.mute, self.status, self.mode, self.vendor = 20, 0, 'stop', '5', 'CAST'
        self.down = False
        self.slow = {}             # command -> seconds to wait before answering it, once
        self.fail_status = 0       # status reads answered 500 (a busy device)
        self.drop_after = False    # close the connection after the next answer, without saying so
        self.refuse = set()        # commands answered "failed", once each
        self.chunked = False       # answers in chunked transfer encoding (two chunks, with an extension)
        self.chunk_size = '%x'     # how the chunk size is written
        self.inputs = ['wifi', 'line-in', 'auxIn', 'optical', 'fancy-new'] if tls else None  # None: an older device
        self.meta = {'Title': 'A'}  # Title, Artist, Album as text; sent as the hex of their UTF-8 bytes
        self.meta_raw = {}          # sent as they are (bytes as hex, or plain text from older firmware)
        self.totlen, self.pos, self.pos_at = 0, 0, time.time()  # ms; the position runs on while playing
        wiim = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def setup(self):
                wiim.conns += 1
                super().setup()

            def do_GET(self):
                if wiim.down:
                    self.close_connection = True
                    return
                cmd = self.path.split('command=', 1)[1] if 'command=' in self.path else ''
                wiim.calls.append(cmd)
                delay = wiim.slow.pop(cmd, 0)
                if delay:
                    time.sleep(delay)
                if cmd == 'getPlayerStatusEx' and wiim.fail_status > 0:
                    wiim.fail_status -= 1
                    self.send_response(500)
                    self.send_header('Content-Length', '0')
                    self.end_headers()
                    return
                body = wiim.answer(cmd).encode()
                try:
                    self.send_response(200)
                    if wiim.chunked:
                        self.send_header('Transfer-Encoding', 'chunked')
                        self.end_headers()
                        half = len(body) // 2
                        for part in (body[:half], body[half:]):
                            if part:
                                self.wfile.write(b'%s;ext=1\r\n%s\r\n' % ((wiim.chunk_size % len(part)).encode(), part))
                        self.wfile.write(b'0\r\n\r\n')
                    else:
                        self.send_header('Content-Length', str(len(body)))
                        self.end_headers()
                        self.wfile.write(body)
                except OSError:
                    pass  # the plugin gave up waiting
                if wiim.drop_after:
                    wiim.drop_after = False
                    self.close_connection = True

            def log_message(self, *a):
                pass

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        self.srv.daemon_threads = True
        if tls:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(*make_cert(WORK, 'wiim'))
            self.srv.socket = ctx.wrap_socket(self.srv.socket, server_side=True)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def answer(self, cmd):
        if cmd in self.refuse:
            self.refuse.discard(cmd)
            return 'failed'
        if cmd == 'getAudioInputCapbility':
            # with a numeric mode in the list and a "mode" after it, which are not inputs
            return json.dumps({'ver': '1.0', 'audioInput': [{'mode': m} for m in self.inputs] + [{'mode': 7, 'name': 'odd'}],
                               'mode': 'stray'}) if self.inputs else 'unknown command'
        if cmd == 'getStatusEx':
            return json.dumps({'DeviceName': 'WiiM Sound Test', 'project': 'WiiM_Sound', 'firmware': 'Linkplay.5.2.1'})
        if cmd == 'getPlayerStatusEx':
            st = {'status': self.status, 'vol': str(self.vol), 'mute': str(self.mute), 'mode': self.mode,
                  'vendor': self.vendor, 'curpos': str(self.position()), 'totlen': str(self.totlen)}
            st.update({k: v.encode().hex().upper() for k, v in self.meta.items()})
            st.update(self.meta_raw)
            return json.dumps(st)
        if cmd in ('setPlayerCmd:resume', 'setPlayerCmd:pause'):
            self.seek(self.position())
        if cmd.startswith('setPlayerCmd:vol:'):
            self.vol = int(cmd.split(':')[2])
        elif cmd.startswith('setPlayerCmd:mute:'):
            self.mute = int(cmd.split(':')[2])
        elif cmd == 'setPlayerCmd:resume':
            self.status = 'play'
        elif cmd == 'setPlayerCmd:pause':
            self.status = 'pause'
        elif cmd.startswith('setPlayerCmd:switchmode:line-in'):
            self.mode, self.vendor = '40', ''
        elif cmd == 'bogus':
            return 'unknown command'
        return 'OK'

    def position(self, at=None):
        return self.pos + (int(((at or time.time()) - self.pos_at) * 1000) if self.status == 'play' else 0)

    def seek(self, ms):
        self.pos, self.pos_at = ms, time.time()

    def sets(self):
        return [c for c in self.calls if not c.startswith('get')]


wiim = Wiim()
old = Wiim(tls=False)  # an older LinkPlay device: plain HTTP only
DEV = {'id': '7', 'name': 'Kitchen', 'plugin': 'wiim', 'stateSource': 'plugin',
       'config': {'host': '127.0.0.1', 'port': wiim.port, 'https': True}}
FIRST = []  # devices listed before DEV
EXTRA = []  # more devices in the Hub's list


MEDIA = [True]  # the Hub has the capability device_state_media
TRICKLE = [False]  # /api/status a byte every 0.3 s (a Hub that stalls)


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/api/status':
            # a long list first: the name comes after the plugin's first read. The name also stands
            # outside the list, which does not count
            caps = ['cap_%03d' % i for i in range(120)] + ['device_state'] + (['device_state_media'] if MEDIA[0] else [])
            body = json.dumps({'ok': True, 'version': '4.1.0', 'capabilities': caps,
                               'note': ['device_state_media']}).encode()
            if TRICKLE[0]:
                self.send_response(200)
                self.end_headers()
                try:
                    for b in body:
                        self.wfile.write(bytes([b]))
                        self.wfile.flush()
                        time.sleep(0.3)
                except OSError:
                    pass
                return
        else:
            body = json.dumps({'devices': FIRST + [DEV, {'id': '1', 'name': 'TV', 'commands': [{'name': 'x'}]}] + EXTRA}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


hub = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), HubApi)
threading.Thread(target=hub.serve_forever, daemon=True).start()

hub_sock_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_sock_path):
    os.unlink(hub_sock_path)
hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_sock.bind(hub_sock_path)
hub_sock.settimeout(0.1)
reports, replies = [], {}


def read_hub():
    while True:
        try:
            m = json.loads(hub_sock.recv(65536))
        except socket.timeout:
            continue
        except OSError:
            return
        if 'reporter' in m:
            m['_t'] = time.time()  # when it arrived
            reports.append(m)
        elif 'id' in m:
            replies[m['id']] = m


threading.Thread(target=read_hub, daemon=True).start()


def last_state():
    for r in reversed(reports):
        for s in r['states']:
            if s['device'] == '7':
                return s
    return None


p = Plugin(BIN, WORK, 'wiim', {'HARMONY_HUB_SOCKET': hub_sock_path})
cfg = dict(DEV['config'], volume_step=2, hold_step=3, max_volume=30)
n = [0]


def send(cmd, action='tap', dev='7', host='127.0.0.1', config=None, **kw):
    n[0] += 1
    rid = str(n[0])
    p.send(cmd, action, id=rid, device_id=dev, host=host, config=config or cfg, **kw)
    return rid


def reply(rid):
    return wait_for(lambda: replies.get(rid), 4)


print('[*] check')
p.clear_status()
p.send('pair', 'start_pair', host='127.0.0.1', port=wiim.port)
st = p.status()
check('check finds the device', st and st['ok'] and st['stage'] == 'done' and 'WiiM Sound Test' in st['message'])
check('over HTTPS, and sets the fields (a port was named)', st and 'HTTPS' in st['message']
      and st.get('config') == {'https': True, 'port': wiim.port})
check('names the inputs as the Input commands do', st and st['message'].endswith('Inputs: Network, Line In, Aux In, Optical, fancy-new'))
p.clear_status()
p.send('pair', 'start_pair', host='127.0.0.1', port=old.port)
st = p.status()
check('check finds a plain-HTTP device after HTTPS fails', st and st['ok'] and 'plain HTTP' in st['message']
      and st.get('config') == {'https': False, 'port': old.port})
check('a device without the input query still passes, without a list', st and st['ok'] and 'Inputs' not in st['message'])
p.clear_status()
p.send('pair', 'start_pair', host='127.0.0.1', port=9)
st = p.status()
check('nothing on the port: both named', st and not st['ok'] and 'HTTPS port 9, HTTP port 9' in st['message'])
p.clear_status()
p.send('pair', 'start_pair')
st = p.status()
check('check without a host asks for one', st and not st['ok'] and 'IP address' in st['message'])
p.clear_status()
t = time.time()
p.send('pair', 'start_pair', host='wiim.example')
st = p.status()
check('check on a name whose lookup hangs gives up within 1.5 s, looked up once',
      st and not st['ok'] and 'No address found' in st['message'] and time.time() - t < 1.0)

print('[*] state from the Hub list')
s = wait_for(last_state, 6)
check('state reported before any command', s and s['available'] and s['power'] == 'on')
check('volume 0.20, idle, Chromecast', s and s['volume'] == 0.2 and s['playing'] == 'idle' and s['app'] == 'Chromecast')

print('[*] commands')
check('Play', reply(send('Play'))['ok'] and 'setPlayerCmd:resume' in wiim.calls)
check('state follows Play', wait_for(lambda: (last_state() or {}).get('playing') == 'playing', 5))
k = len(reports)
wait_for(lambda: len(reports) > k, 5)
time.sleep(2.2)  # REPORT_GAP_MS has passed, the next heartbeat (HEARTBEAT_MS 4 s here) is 1.8 s away
k, t0 = len(reports), time.time()
reply(send('Pause'))
check('state follows Pause', wait_for(lambda: (last_state() or {}).get('playing') == 'paused', 5))
after = [s['playing'] for r in reports[k:] for s in r['states'] if s['device'] == '7']
check('the first report after a command has the new state, not the old one', after[:1] == ['paused'])
check('the new state within 1.5 s', time.time() - t0 < 1.5)
reply(send('Play'))
wait_for(lambda: (last_state() or {}).get('playing') == 'playing', 5)
wiim.calls.clear()
r = send('VolumeUp', 'press')
check('VolumeUp press steps 2', reply(r)['ok'] and wait_for(lambda: wiim.vol == 22))
send('VolumeUp', 'repeat')
send('VolumeUp', 'repeat')
check('repeats step hold_step', wait_for(lambda: wiim.vol == 28))
send('VolumeUp', 'repeat')
check('max_volume stops the volume', wait_for(lambda: wiim.vol == 30))
send('VolumeUp', 'repeat')
send('VolumeUp', 'release')
time.sleep(0.5)
check('no step over max_volume', wiim.vol == 30 and 'setPlayerCmd:vol:31' not in wiim.calls)
send('VolumeDown', 'repeat', ts=1)  # waited too long in the queue
time.sleep(0.4)
check('stale repeat dropped', wiim.vol == 30)
wiim.vol = 10  # changed in the app
time.sleep(3.2)
check('VolumeDown reads the volume again first', reply(send('VolumeDown'))['ok'] and wait_for(lambda: wiim.vol == 8))
check('SetVolume', reply(send('SetVolume', value=25))['ok'] and wiim.vol == 25)
check('SetVolume capped at max_volume', reply(send('SetVolume', value=90))['ok'] and wiim.vol == 30)
check('MuteToggle on', reply(send('MuteToggle'))['ok'] and wiim.mute == 1)
check('MuteToggle off', reply(send('MuteToggle'))['ok'] and wiim.mute == 0)
check('MuteOn, then MuteToggle unmutes', reply(send('MuteOn'))['ok'] and wiim.mute == 1
      and reply(send('MuteToggle'))['ok'] and wiim.mute == 0)
k = len(wiim.calls)
r13, r0 = reply(send('Preset13')), reply(send('Preset', value=0))
check('presets outside 1-12 refused without a request', r13['ok'] is False and r13.get('reason') == 'preset must be 1 to 12'
      and r0['ok'] is False and r0.get('reason') == 'preset must be 1 to 12' and len(wiim.calls) == k)
check('Preset3', reply(send('Preset3'))['ok'] and 'MCUKeyShortClick:3' in wiim.calls)
# source switches are spaced SOURCE_GAP_MS (1 s in this build): the next ones wait their turn
check('Preset with value', reply(send('Preset', value=11))['ok'] and wait_for(lambda: 'MCUKeyShortClick:11' in wiim.calls, 3))
check('InputLineIn', reply(send('InputLineIn'))['ok'] and wait_for(lambda: 'setPlayerCmd:switchmode:line-in' in wiim.calls, 3))
check('source Line In in the state', wait_for(lambda: (last_state() or {}).get('app') == 'Line In', 5))
check('InputAux', reply(send('InputAux'))['ok'] and wait_for(lambda: 'setPlayerCmd:switchmode:auxIn' in wiim.calls, 3))
check('Input:<mode>', reply(send('Input:HDMI'))['ok'] and wait_for(lambda: 'setPlayerCmd:switchmode:HDMI' in wiim.calls, 3))
time.sleep(1.3)
k = len(wiim.calls)
ok = all(reply(send('Preset%d' % n))['ok'] for n in (1, 2, 3))
time.sleep(2.5)
sw = [c for c in wiim.calls[k:] if c.startswith('MCUKeyShortClick')]
check('quick presets: the first, then only the last', ok and sw == ['MCUKeyShortClick:1', 'MCUKeyShortClick:3'])
time.sleep(1.3)
k = len(wiim.calls)
send('Preset5'); send('Preset6'); reply(send('Pause'))
time.sleep(1.8)
check('Pause drops a waiting switch', 'MCUKeyShortClick:5' in wiim.calls[k:] and 'MCUKeyShortClick:6' not in wiim.calls[k:])
time.sleep(1.3)
k = len(wiim.calls)
wiim.refuse.add('MCUKeyShortClick:7')
r1 = reply(send('Preset7'))
r2 = reply(send('Preset7'))  # pressed again within SOURCE_GAP_MS, after the refusal
check('a refused switch fails', r1['ok'] is False)
check('the same switch again after a refusal waits its turn, then goes out (not dropped)',
      r2['ok'] and wait_for(lambda: wiim.calls[k:].count('MCUKeyShortClick:7') == 2, 3))
check('Raw command URL-encoded', reply(send('Raw:EQLoad:Bass Booster'))['ok'] and 'EQLoad:Bass%20Booster' in wiim.calls)
check('device refusal is a failure', reply(send('Raw:bogus'))['ok'] is False)
wiim.chunked = True
k = wiim.conns
check('chunked answer: a refusal is a failure', reply(send('Raw:bogus'))['ok'] is False)
t = time.time()
check('chunked answer: OK is a success, without waiting for the connection to end',
      reply(send('Raw:EQLoad:Flat'))['ok'] and time.time() - t < 0.6)
check('chunked answer: the connection is kept', wiim.conns == k)
wiim.chunk_size = '0x%x'
check('chunked answer: a size that is not plain hex digits is refused', reply(send('Raw:EQLoad:Flat'))['ok'] is False)
wiim.chunk_size = '%x'
wiim.chunked = False
check('unknown command refused', reply(send('Frobnicate'))['ok'] is False)
check('PowerOff pauses', reply(send('PowerOff'))['ok'] and wiim.calls[-1] == 'setPlayerCmd:pause')
calls = len(wiim.calls)
cfg['pause_on_power_off'] = False
check('PowerOff without pause sends nothing', reply(send('PowerOff'))['ok'] and len(wiim.calls) == calls)
check('PowerOn sends nothing', reply(send('PowerOn'))['ok'] and len(wiim.calls) == calls)
check('connections kept alive', wiim.conns < len(wiim.calls) / 2)
print('    %d requests over %d connections' % (len(wiim.calls), wiim.conns))

ocfg = dict(cfg, https=False, port=old.port)
check('commands over plain HTTP', reply(send('Play', dev='10', config=ocfg))['ok'] and 'setPlayerCmd:resume' in old.calls)

print('[*] source names')
for mode, vendor, app in (('47', '', 'Line In 2'), ('60', '', 'Aux In'), ('12', '', 'Network'), ('33', 'Roon', 'Roon'),
                          ('0', '', '')):
    wiim.mode, wiim.vendor = mode, vendor
    check('mode %s%s: %s' % (mode, ' (%s)' % vendor if vendor else '', app or 'no source'),
          wait_for(lambda: ((last_state() or {}).get('app') or '') == app, 3))
wiim.mode, wiim.vendor = '5', 'CAST'

print('[*] media fields')
check('the Hub has them: logged', p.logged('the Hub takes title, artist, album and time'))
check('title decoded from hex', wait_for(lambda: (last_state() or {}).get('title') == 'A', 3))
s = last_state()
check('no artist, album, time: null', s and s['artist'] is None and s['album'] is None and s['elapsed'] is None
      and s['duration'] is None)
reply(send('Play'))
wiim.meta = {'Title': 'Kaltes Herz', 'Artist': 'Cast of Frozen', 'Album': 'Die Eiskönigin Völlig Unverfroren'}
wiim.totlen = 105093
wiim.seek(11500)  # half a second past a whole one: the cut to seconds leaves the check room on both sides
k_track = len(reports)
check('a new track: title, artist, album', wait_for(lambda: (last_state() or {}).get('title') == 'Kaltes Herz', 4))
s = last_state()
check('UTF-8 text kept', s and s['artist'] == 'Cast of Frozen' and s['album'] == 'Die Eiskönigin Völlig Unverfroren')
check('position and length in seconds', s and s['duration'] == 105 and 11 <= s['elapsed'] <= 14)
time.sleep(0.5)
k = len(reports)
time.sleep(6.5)
n_smooth = sum(1 for r in reports[k:] for s in r['states'] if s['device'] == '7')
check('a position that only runs on: heartbeats only (%d reports in 6.5 s)' % n_smooth, n_smooth <= 3)
lag = [wiim.position(r['_t']) / 1000 - s['elapsed'] for r in reports[k_track:] for s in r['states']
       if s['device'] == '7' and s.get('elapsed') is not None]
check('each report: the position as it is then, cut to seconds once (%s)' % ', '.join('%.2f' % x for x in lag),
      len(lag) >= 2 and all(-0.05 <= x < 1.05 for x in lag))
k = len(reports)
wiim.seek(80000)
check('a seek is reported soon', wait_for(lambda: any(79 <= s['elapsed'] <= 84 for r in reports[k:] for s in r['states']
                                                      if s['device'] == '7'), 3.5))
reply(send('Pause'))
check('paused: the position stays', wait_for(lambda: (last_state() or {}).get('playing') == 'paused', 4))
e = last_state()['elapsed']
time.sleep(3.5)
check('... in the next report too', last_state()['elapsed'] == e)
wiim.totlen = 0  # radio
reply(send('Play'))
check('no length (radio): no time', wait_for(lambda: (last_state() or {}).get('duration', 0) is None, 4)
      and last_state()['elapsed'] is None and last_state()['title'] == 'Kaltes Herz')
for name, raw, want in (('a placeholder is no title', {'Title': '756E6B6E6F776E'}, None),
                        ('plain text from older firmware', {'Title': 'Hello World'}, 'Hello World'),
                        ('plain text of hex digits that give no UTF-8', {'Title': '1984'}, '1984'),
                        ('control characters become one space', {'Title': '41010942'}, 'A B'),
                        ('hex that gives broken UTF-8: plain text', {'Title': '41FF42'}, '41FF42'),
                        ('a 00 byte: taken as plain text', {'Title': '410042'}, '410042'),
                        ('spaces at the ends dropped', {'Title': '202041200A'}, 'A'),
                        ('C1 control characters too', {'Title': '41C28542'}, 'A B')):
    wiim.meta_raw = raw
    check(name, wait_for(lambda: (last_state() or {}).get('title', 'x') == want, 4))
wiim.meta_raw = {'Title': ('ä' * 200).encode().hex()}
check('cut at 127 bytes, before a whole character', wait_for(lambda: (last_state() or {}).get('title') == 'ä' * 63, 4))
wiim.meta_raw = {'Title': ('€' * 300).encode().hex()}  # 900 hex digits: longer than the plugin reads
check('a long title in hex, cut while read', wait_for(lambda: (last_state() or {}).get('title') == '€' * 42, 4))
wiim.meta_raw = {}
wiim.meta = {'Title': 'A'}
reply(send('Pause'))
wait_for(lambda: (last_state() or {}).get('playing') == 'paused', 4)

print('[*] a device that cannot be reached, a name that cannot be looked up')
accepted = []
hole = socket.socket()
hole.bind(('127.0.0.1', 0))
hole.listen(8)


def take():
    while True:
        try:
            accepted.append(hole.accept()[0])  # kept open, never answered: TLS waits
        except OSError:
            return


threading.Thread(target=take, daemon=True).start()
hcfg = dict(cfg, port=hole.getsockname()[1])
t = time.time()
r = reply(send('Play', dev='8', config=hcfg))
tf = time.time()  # the attempt failed about now
check('no TLS answer: the command fails', r['ok'] is False and len(accepted) == 1)
t = time.time()
r = reply(send('Next', dev='8', config=hcfg))
check('the next key right after: "offline" at once, no new connection',
      r['ok'] is False and r.get('reason') == 'offline' and time.time() - t < 0.3 and len(accepted) == 1)
check('PowerOn still accepted', reply(send('PowerOn', dev='8', config=hcfg))['ok'])
check('PowerOff without pause still accepted', reply(send('PowerOff', dev='8', config=dict(hcfg, pause_on_power_off=False)))['ok'])
check('PowerOff that pauses: "offline"',
      reply(send('PowerOff', dev='8', config=dict(hcfg, pause_on_power_off=True))).get('reason') == 'offline')
check('another device is served meanwhile', reply(send('Play'))['ok'])
time.sleep(max(0, tf + 1.1 - time.time()))
r = reply(send('Next', dev='8', config=hcfg))
check('still "offline" 1.1 s after the failure (the window starts at the failure)',
      r.get('reason') == 'offline' and len(accepted) == 1)
time.sleep(max(0, tf + 1.7 - time.time()))  # FAIL_FAST_MS (1.5 s in this build) after the failure
reply(send('Play', dev='8', config=hcfg))
check('tried again once FAIL_FAST_MS passed', len(accepted) == 2)
t = time.time()
r = reply(send('Play', dev='9', host='kitchen.example', config=dict(cfg, host='kitchen.example')))
check('a name whose lookup hangs: the command fails within 1.5 s', r['ok'] is False and time.time() - t < 1.5)
check('and it is logged', p.logged('kitchen.example: no address found'))
t = time.time()
check('another device is served right after', reply(send('Pause'))['ok'] and time.time() - t < 0.5)
hole.close()
for c in accepted:
    c.close()

print('[*] slow answers and missed reads')
time.sleep(1.2)
wiim.calls.clear()
check('kept connection: Play', reply(send('Play'))['ok'])
wiim.slow['setPlayerCmd:next'] = 1.2  # over WIIM_TIMEOUT_MS (0.8 s in this build)
r = reply(send('Next'))
time.sleep(0.8)
check('a late answer is a failure', r['ok'] is False)
check('a late answer is not sent again', wiim.calls.count('setPlayerCmd:next') == 1)
wiim.drop_after = True
reply(send('Play'))
time.sleep(0.2)
k = len(wiim.calls)
check('a connection the device closed is opened again', reply(send('Previous'))['ok']
      and wiim.calls[k:].count('setPlayerCmd:prev') == 1)
check('available before the missed read', wait_for(lambda: (last_state() or {}).get('available') is True, 4))
k = len(reports)
wiim.fail_status = 1
check('the missed read happened', wait_for(lambda: wiim.fail_status == 0, 4))
time.sleep(1.5)
check('one missed read is not reported', all(s.get('available') for r in reports[k:] for s in r['states'] if s['device'] == '7'))
wiim.fail_status = 5  # missed, tried again, then 3 offline reads (OFFLINE_FAST_MS, 1 s in this build)
check('missed twice: unavailable', wait_for(lambda: (last_state() or {}).get('available') is False, 6))
t = time.time()
check('back soon after', wait_for(lambda: (last_state() or {}).get('available') is True, 6))
print('    available again after %.1f s' % (time.time() - t))

print('[*] a new device in a full list')
def off(i):  # a listed device that is never reached (nothing listens on port 9)
    return {'id': str(i), 'plugin': 'wiim', 'stateSource': 'plugin', 'config': {'host': '127.0.0.1', 'port': 9}}
EXTRA[:] = [off(30 + i) for i in range(5)]
check('six devices reported', wait_for(lambda: p.logged('reporting the state of 6 device(s)'), 5))
time.sleep(1)
k, kr = wiim.conns, len(reports)
FIRST[:] = [off(40)]  # a new one listed first, and the last one gone: still six
EXTRA[:] = [off(30 + i) for i in range(4)]
check('the new device is reported',
      wait_for(lambda: any(s['device'] == '40' for r in reports[kr:] for s in r['states']), 5))
time.sleep(1)
check('the devices still listed keep their connection (no eviction cascade)', wiim.conns == k)
FIRST[:] = []
EXTRA[:] = []
print('[*] offline')
wiim.down = True
wiim.srv.shutdown()
wiim.srv.socket.close()
check('offline reported', wait_for(lambda: (last_state() or {}).get('available') is False, 8))
check('command to an offline device fails', reply(send('Play'))['ok'] is False)

print('[*] more devices than the plugin reports')
EXTRA[:] = [{'id': str(20 + i), 'plugin': 'wiim', 'stateSource': 'plugin', 'config': {'host': '127.0.0.1', 'port': 9}}
            for i in range(6)]
check('the ones over the limit are logged',
      wait_for(lambda: p.logged('1 more device(s) have the plugin as state source: not reported (6 at most)'), 5))

print('[*] heartbeat and stop')
k = len(reports)
time.sleep(4.5)
check('heartbeat', len(reports) > k)
check('stops on SIGTERM', p.stop() == 0)

print('[*] a Hub that answers its status a byte at a time')
EXTRA[:] = []
DEV['config'] = {'host': '127.0.0.1', 'port': old.port, 'https': False}
old.meta = {'Title': 'Kaltes Herz'}
TRICKLE[0] = True
k = len(reports)
os.makedirs(os.path.join(WORK, 'trickle'), exist_ok=True)
t = time.time()
p = Plugin(BIN, os.path.join(WORK, 'trickle'), 'wiim', {'HARMONY_HUB_SOCKET': hub_sock_path})
s = wait_for(lambda: next((s for r in reports[k:] for s in r['states'] if s['device'] == '7' and s['available']), None), 8)
check('given up after the time in all: the state is reported (after %.1f s)' % (time.time() - t),
      s and 'title' not in s and time.time() - t < 6)
check('stops on SIGTERM', p.stop() == 0)
TRICKLE[0] = False

print('[*] a Hub without the media fields')
MEDIA[0] = False
k = len(reports)
os.makedirs(os.path.join(WORK, 'nomedia'), exist_ok=True)
p = Plugin(BIN, os.path.join(WORK, 'nomedia'), 'wiim', {'HARMONY_HUB_SOCKET': hub_sock_path})
check('logged', wait_for(lambda: p.logged('the Hub has no media fields'), 4))
s = wait_for(lambda: next((s for r in reports[k:] for s in r['states'] if s['device'] == '7' and s['available']), None), 6)
check('reported as before, without the media fields (the name outside the list does not count)',
      s and s['power'] == 'on' and 'title' not in s and 'elapsed' not in s)
check('stops on SIGTERM', p.stop() == 0)
hub.shutdown()
hub_sock.close()
if failures:
    print('[-] %d failed: %s' % (len(failures), ', '.join(failures)))
    sys.exit(1)
print('[+] wiim: all passed')
