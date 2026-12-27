#!/usr/bin/env python3
"""eversolo against a fake Eversolo (its HTTP API: a bare status line, no headers, the connection
closed after each answer) and a fake Hub (its device list on 127.0.0.1:18089 and its report socket).
The answers have the shape of a DMP-A6 on firmware 1.6.40; the DMP-A10's input list has its tags.
scripts/run_host_tests.sh has the timing the plugin is built with; every name lookup hangs.
Usage: test_fake_eversolo.py <bin> <work>"""
import http.server, json, os, socket, sys, threading, time
from urllib.parse import parse_qs, urlparse
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT, WOL_PORT = 18089, 19009
MAC = '02:00:00:AA:BB:01'
A6 = [('Internal player', 'XMOS'), ('Bluetooth In', 'BT'), ('USB-B In', 'USB'), ('Optical In', 'SPDIF'),
      ('Coaxial In', 'RCA'), ('ARC In', 'EARC')]
A10 = [('Internal player', 'XMOS'), ('Bluetooth In', 'BT'), ('USB-B In', 'USB'), ('Optical 1 In', 'SPDIF'),
       ('Optical 2 In', 'SPDIF1'), ('Coaxial 1 In', 'RCA'), ('Coaxial 2 In', 'RCA0'), ('ARC In', 'EARC'),
       ('RCA 1 In', 'RCA_A'), ('RCA 2 In', 'RCA_A2'), ('XLR In', 'XLR_A')]
os.makedirs(WORK, exist_ok=True)


class Eversolo:
    def __init__(self, model='DMP-A6', inputs=A6, port=0):
        self.model, self.inputs = model, list(inputs)
        self.calls = []
        self.state, self.play_status = 0, 0
        self.vol, self.mute, self.lock, self.cur = 100, False, False, 0
        self.title = 'Song'
        self.subtitle = 'LOCAL'
        self.ignore = {}      # path part -> how many times it is answered 200 without doing it
        self.fail = set()     # path parts answered 200 with status 405 in the JSON
        self.starting = set()  # path parts answered 200 with status 803 in the JSON (the player is not up yet)
        self.silent = set()   # path parts that are read and never answered
        self.cut = False      # getState answers cut short
        self.no_volume = False
        self.text = False     # commands answer without JSON
        self.running, self.port = False, port
        self.start()

    def start(self):
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', self.port))
        self.srv.listen(16)
        self.port, self.running = self.srv.getsockname()[1], True
        threading.Thread(target=self.serve, args=(self.srv,), daemon=True).start()

    def stop(self):
        """Off: nothing listens any more"""
        self.running = False
        self.srv.shutdown(socket.SHUT_RDWR)
        self.srv.close()

    def serve(self, srv):
        while True:
            try:
                c, _ = srv.accept()
            except OSError:
                return
            threading.Thread(target=self.one, args=(c,), daemon=True).start()

    def one(self, c):
        with c:
            req = b''
            while b'\r\n\r\n' not in req:
                b = c.recv(4096)
                if not b:
                    return
                req += b
            path = req.split(b' ')[1].decode()
            self.calls.append(path)
            if any(s in path for s in self.silent):
                time.sleep(3)
                return
            body = self.answer(path)
            if self.cut and 'getState' in path:
                body = body[:body.index('"currenttVolume":') + 18]  # 100 becomes 1
            try:
                c.sendall(b'HTTP/1.1 200 OK\r\n\r\n' + body.encode('utf-8', 'surrogateescape'))
            except OSError:
                pass

    def answer(self, path):
        u = urlparse(path)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        name = u.path.rsplit('/', 1)[1]
        if any(s in path for s in self.fail):
            return json.dumps({'status': 405, 'msg': 'Method Not Allowed: [%s]' % name}, separators=(',', ':'))
        if any(s in path for s in self.starting):
            return json.dumps({'status': 803, 'msg': 'The application element returns data that is empty or incorrect'}, separators=(',', ':'))
        if name == 'getState':
            return self.get_state()
        if name == 'getInputAndOutputList':
            icon = '/SystemSettings/getItemSettingIcon?iconName=%s.png'
            return json.dumps({
                'status': 200, 'isSupportHideInput': True, 'hideInputTag': '',
                'inputData': [{'name': n, 'historyName': n, 'tag': t, 'isEdit': False, 'index': i, 'icon': icon % t,
                               'selecticon': icon % (t + '_select')} for i, (n, t) in enumerate(self.inputs)],
                'inputIndex': self.cur,
                'outputData': [{'name': 'BAL-XLR', 'tag': 'XLR', 'enable': True}, {'name': 'HDMI', 'tag': 'HDMI', 'enable': True}],
                'outputIndex': 1}, separators=(',', ':'), ensure_ascii=False)
        if u.path == '/ZidooControlCenter/getModel':
            return json.dumps({'status': 200, 'model': self.model, 'disModel': self.model, 'deviceName': 'Test ' + self.model,
                               'net_mac': MAC, 'firmware': 'v1.6.40'}, separators=(',', ':'))
        for s in list(self.ignore):
            if s in path and self.ignore[s] > 0:
                self.ignore[s] -= 1
                return '{"status":200}'
        if name == 'playOrPause':
            self.state = 4 if self.state == 3 else 3
            self.play_status = 2 if self.state == 4 else 1
        elif name == 'setMuteVolume':
            self.mute = q['isMute'] == '1'
        elif name == 'setInputList':
            i = int(q['index'])
            if self.inputs[i][1] == q['tag']:
                self.cur = i
        elif name == 'sendkey' and u.path.startswith('/ControlCenter/') and q['key'] in ('Key.VolumeUp', 'Key.VolumeDown'):
            if not self.lock:
                self.vol = max(0, min(200, self.vol + (4 if q['key'] == 'Key.VolumeUp' else -4)))
        elif name in ('playNext', 'playLast', 'setPowerOption') or u.path == '/ZidooControlCenter/RemoteControl/sendkey':
            pass
        else:
            return json.dumps({'status': 405, 'msg': 'Method Not Allowed: [%s]' % name}, separators=(',', ':'))
        return 'ok' if self.text else '{"status":200}'

    def get_state(self):
        vol = {'maxVolume': 200, 'currenttVolume': self.vol, 'minVolume': 0, 'isMute': self.mute, 'volumeTag': 'RCA',
               'intputTag': '%s-%s' % (self.inputs[self.cur][1], self.inputs[self.cur][1]), 'display': '0 dB',
               'isLock': self.lock, 'isVolumeEnable': True}
        if self.no_volume:
            del vol['currenttVolume']
        return json.dumps({
            'state': self.state, 'position': 0, 'duration': 0,
            'playingMusic': {'title': self.title, 'albumArt': 'http://127.0.0.1/' + 'a' * 700} if self.state else {},
            'playType': 5,
            'everSoloPlayInfo': {'playStatus': self.play_status, 'playType': 5, 'playTypeSubtitle': self.subtitle},
            'volumeData': vol,
            'deviceInfo': {'version': 'v1.6.40', 'deviceName': 'Test ' + self.model, 'model': self.model, 'net_mac': MAC},
        }, separators=(',', ':'), ensure_ascii=False)

    def sets(self):
        return [c for c in self.calls if '/get' not in c]

    def count(self, part):
        return sum(part in c for c in self.calls)


ev = Eversolo()
a10 = Eversolo('DMP-A10', A10)
DEV = {'id': '7', 'name': 'Office', 'plugin': 'eversolo', 'stateSource': 'plugin',
       'config': {'host': '127.0.0.1', 'port': ev.port, 'mac': ''}}
EXTRA = []


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = json.dumps({'devices': [{'id': '1', 'name': 'TV', 'commands': [{'name': 'x'}]}, DEV] + EXTRA}).encode()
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
reports, replies, garbled = [], {}, []


def read_hub():
    while True:
        try:
            raw = hub_sock.recv(65536)
        except OSError:
            return
        try:
            m = json.loads(raw)
        except ValueError:  # the Hub refuses text that is not UTF-8 too
            garbled.append(raw)
            continue
        if 'reporter' in m:
            m['at'] = time.time()
            reports.append(m)
        elif 'id' in m:
            replies[m['id']] = m


threading.Thread(target=read_hub, daemon=True).start()


def wol_socket(addr):
    """Counts the magic packets for MAC that reach addr (the build sends the broadcast to 127.0.0.2)"""
    s, got = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), []
    s.bind((addr, WOL_PORT))
    want = b'\xff' * 6 + bytes.fromhex(MAC.replace(':', '')) * 16

    def run():
        while True:
            got.append(s.recv(2048) == want)
    threading.Thread(target=run, daemon=True).start()
    return got


unicast, broadcast = wol_socket('127.0.0.1'), wol_socket('127.0.0.2')


def last(dev='7'):
    for r in reversed(reports):
        for s in r['states']:
            if s['device'] == dev:
                return s
    return {}


def is_state(timeout=6, dev='7', **want):
    return wait_for(lambda: all(last(dev).get(k, '-') == v for k, v in want.items()), timeout)


p = Plugin(BIN, WORK, 'eversolo', {'HARMONY_HUB_SOCKET': hub_sock_path})
n = [0]


def send(cmd, action='tap', dev='7', to=None, host='127.0.0.1', **config):
    n[0] += 1
    rid = str(n[0])
    kw = {'ts': config.pop('ts')} if 'ts' in config else {}
    port = config.pop('port', (to or ev).port)
    p.send(cmd, action, id=rid, device_id=dev, host=host, port=port, config=config, **kw)
    return rid


def reply(rid, timeout=4):
    return wait_for(lambda: replies.get(rid), timeout) or {'ok': None, 'reason': 'no reply'}


def pair(**kw):
    p.clear_status()
    p.send('pair', 'start_pair', **kw)
    return p.status() or {'ok': None, 'message': ''}


print('[*] check')
st = pair(host='127.0.0.1', port=ev.port)
check('Check names the device, its firmware and its inputs', st['ok'] and st['stage'] == 'done' and st['message'] ==
      'Found Test DMP-A6 (DMP-A6, firmware v1.6.40). Inputs: Internal player, Bluetooth In, USB-B In, Optical In, Coaxial In, ARC In')
check('Check fills in the MAC address', st.get('config') == {'mac': MAC})
st = pair(host='127.0.0.1', port=a10.port)
check('Check lists all 11 inputs of a DMP-A10', st['ok'] and st['message'].endswith('RCA 1 In, RCA 2 In, XLR In'))
st = pair(host='127.0.0.1', port=9)
check('Check on a device that is off asks whether it is on', st['ok'] is False and 'Is the device on?' in st['message'])
ev.fail.add('getModel')
st = pair(host='127.0.0.1', port=ev.port)
check('Check refuses an error that comes with HTTP 200', st['ok'] is False and 'not as an Eversolo' in st['message'])
ev.fail.clear()
ev.starting.add('getModel')
st = pair(host='127.0.0.1', port=ev.port)
check('Check on a device that is starting says so', st['ok'] is False and st['message'].endswith('the device is still starting'))
ev.starting.clear()
ev.silent.add('getModel')
st = pair(host='127.0.0.1', port=ev.port)
check('Check on a device that never answers says so', st['ok'] is False and st['message'].endswith('the device did not answer'))
ev.silent.clear()
st = pair()
check('Check without an address asks for one', st['ok'] is False and 'IP address' in st['message'])
t = time.time()
st = pair(host='eversolo.example')
check('Check on a name whose lookup hangs gives up', st['ok'] is False and 'No address found' in st['message'] and time.time() - t < 1.5)

print('[*] state')
check('the state is reported before any command', is_state(available=True, power='on', volume=0.5, muted=False, playing='idle', app='Local'))
ev.state = 3
check('playing', is_state(playing='playing'))
ev.play_status = 3
time.sleep(1)
ev.play_status = 1
ev.state = 4
check('paused', is_state(playing='paused'))
ev.state = 3
is_state(playing='playing')
time.sleep(2.2)
k = len(reports)
ev.state = 0  # between two tracks
time.sleep(0.9)
ev.state = 3
time.sleep(2.5)
check('the short idle of a track change is not reported', 'idle' not in [s['playing'] for r in reports[k:] for s in r['states'] if s['device'] == '7'])
ev.state = 0
check('an idle that lasts is reported', is_state(playing='idle'))
ev.title = 'a "state":3,"isMute":true } ] title'
ev.state = 4
check('a title that looks like JSON does not change the state', is_state(playing='paused', muted=False))
ev.title = 'Song'
ev.subtitle = 'Mü' * 30
check('a long name is cut between characters, at 32 bytes', is_state(app='Mü' * 10 + 'M') and not garbled)
raw = lambda *parts: b''.join(parts).decode('utf-8', 'surrogateescape')
ev.subtitle = raw(b'A\xf5\x80\x80\x80', b'B\xe0\x80\x80', b'C\xed\xa0\x80', b'D\xf0\x80\x80\x80', b'E\xf4\x90\x80\x80', b'F\xc2\x85', b'G\xff', b'H')
check('no overlong form, surrogate, code past U+10FFFF or C1 control reaches the Hub', is_state(app='ABCDEFGH') and not garbled)
ev.subtitle = '\u00a0\u07ff\u0800\ud7ff\ue000\uffff\U00010000\U0010ffff'
check('the characters next to those do', is_state(app=ev.subtitle) and not garbled)
ev.subtitle = 'LOCAL'
is_state(app='Local')
ev.cut = True
k = len(reports)
check('an answer cut short is not taken as a state', is_state(available=False))
check('... nor the part of the volume it holds', all(s['volume'] in (0.5, None) for r in reports[k:] for s in r['states']))
check('... and reports nothing it does not know', last()['volume'] is None and last()['muted'] is None and last()['playing'] is None)
ev.cut = False
check('back when it answers again', is_state(available=True, volume=0.5))

print('[*] volume')
ev.calls.clear()
check('VolumeUp sends the volume key', reply(send('VolumeUp', 'press'))['ok'] and ev.vol == 104)
check('no volume value is ever sent', ev.count('setDevicesVolume') == 0 and ev.count('Key.VolumeUp') == 1)
for _ in range(5):
    time.sleep(0.15)
    send('VolumeUp', 'repeat')
send('VolumeUp', 'release')
time.sleep(0.3)
check('a held key goes on, its release sends nothing', ev.vol == 124)
for _ in range(10):
    send('VolumeUp', 'repeat')
time.sleep(0.5)
check('a burst of repeats is thinned out', ev.count('Key.VolumeUp') <= 8)
v = ev.vol
send('VolumeUp', 'repeat', ts=1)
time.sleep(0.4)
check('a repeat that waited too long is dropped', ev.vol == v)
check('VolumeDown', reply(send('VolumeDown'))['ok'] and ev.vol == v - 4)
check('the new volume is reported', is_state(volume=round(ev.vol / 200, 2)))
ev.vol = 116
check('max_volume: a step below it goes', reply(send('VolumeUp', max_volume=60))['ok'] and ev.vol == 120)
ev.calls.clear()
check('max_volume: no step at it', reply(send('VolumeUp', max_volume=60))['ok'] and ev.vol == 120 and ev.count('sendkey') == 0)
ev.vol = 180  # turned up on the device a moment ago
send('VolumeUp', 'repeat', max_volume=60)
time.sleep(0.4)
check('max_volume: the volume is read before every step, repeats too', ev.vol == 180 and ev.count('getState') >= 2)
check('max_volume never stops VolumeDown', reply(send('VolumeDown', max_volume=60))['ok'] and ev.vol == 176)
ev.no_volume = True
r = reply(send('VolumeUp', max_volume=60))
check('max_volume: an unknown volume stops the step', r['ok'] is False and 'not known' in r['reason'] and ev.vol == 176)
ev.no_volume = False
ev.vol, ev.lock = 200, True
time.sleep(1.5)
ev.calls.clear()
r = reply(send('VolumeDown'))
check('a locked volume gets no key, and the reply says why', r['ok'] is False and 'locked' in r['reason'] and ev.count('sendkey') == 0)
ev.vol, ev.lock = 100, False

print('[*] mute')
time.sleep(1.5)
ev.calls.clear()
check('MuteOn', reply(send('MuteOn'))['ok'] and ev.mute is True)
check('the mute is reported', is_state(muted=True))
check('MuteToggle reads the state and sets the other one', reply(send('MuteToggle'))['ok'] and ev.mute is False
      and ev.sets()[-1].endswith('setMuteVolume?isMute=0'))
check('Key.Mute is never sent', ev.count('Key.Mute') == 0)
time.sleep(1)
ev.calls.clear()
ev.ignore['setMuteVolume'] = 1
reply(send('MuteOn'))
check('a mute the device accepts and ignores is sent once more', wait_for(lambda: ev.mute, 4) and ev.count('setMuteVolume') == 2)
time.sleep(1)
ev.calls.clear()
ev.ignore['setMuteVolume'] = 9
reply(send('MuteOff'))
time.sleep(3)
check('... and not over and over', ev.count('setMuteVolume') == 2 and p.logged('stays muted'))
ev.ignore.clear()
reply(send('MuteOff'))
ev.fail.add('setMuteVolume')
r = reply(send('MuteOn'))
check('a refusal that comes with HTTP 200 is a failure', r['ok'] is False and 'refused' in r['reason'])
ev.fail.clear()

print('[*] transport')
ev.state = 3
ev.calls.clear()
check('Play while playing sends nothing', reply(send('Play'))['ok'] and ev.sets() == [])
check('Pause while playing pauses', reply(send('Pause'))['ok'] and ev.state == 4)
check('Pause while paused does not start it', reply(send('Pause'))['ok'] and ev.state == 4)
check('Play while paused plays', reply(send('Play'))['ok'] and ev.state == 3)
check('PlayPause', reply(send('PlayPause'))['ok'] and ev.state == 4)
reply(send('Play'))
is_state(playing='playing')
ev.state = 0
check('Pause between two tracks is accepted', reply(send('Pause'))['ok'])
ev.state = 3
check('... and pauses the next track', wait_for(lambda: ev.state == 4, 3))


def gap(dev, *cmds, then=3):
    """Presses cmds between two tracks; then: the state after the gap. The toggles sent within 3 s."""
    ev.state = 3
    is_state(playing='playing')
    ev.calls.clear()
    ev.state = 0
    ok = all([reply(send(c, dev=dev))['ok'] for c in cmds])
    if ev.state == 0:
        ev.state = then
    time.sleep(3)
    return ev.count('playOrPause') if ok else None


check('Play between two tracks lets the next track play', gap('7', 'Play') == 0 and ev.state == 3)
check('... and starts a device that stays stopped', gap('7', 'Play', then=0) == 1 and ev.state == 3)
check('... and one that is paused by then', gap('7', 'Play', then=4) == 1 and ev.state == 3)
check('a device that is not polled: Play between two tracks', gap('11', 'Play') == 0 and ev.state == 3)
check('... Pause between two tracks', gap('11', 'Pause') == 1 and ev.state == 4)
check('... Play, then an external input: the player stays stopped', gap('11', 'Play', 'InputOptical', then=0) == 0 and ev.cur == 3)
ev.cur = 0
ev.ignore['setInputList'] = 9
check('... also when the device does not switch at once', gap('11', 'Play', 'InputOptical', then=0) == 0 and ev.count('setInputList') == 2)
ev.ignore.clear()
check('... Play, then the internal player', gap('11', 'Play', 'InputInternal', then=0) == 1 and ev.state == 3)
ev.state = 0
ev.calls.clear()
reply(send('Play', dev='11'))
ev.cur = 3
time.sleep(3)
check('... Play, then an external input chosen on the device', ev.count('playOrPause') == 0)
ev.cur = 0
check('PlayPause takes the place of a Pause that waits', gap('7', 'Pause', 'PlayPause') == 1 and ev.state == 3)
ev.state = 0
is_state(playing='idle')
check('Pause on a stopped device', reply(send('Pause'))['ok'])
ev.state = 3
time.sleep(1.2)
check('... does not pause what is started next', ev.state == 3)
ev.state = 0
is_state(playing='playing')
is_state(playing='idle')
check('Play on a stopped device plays at once', reply(send('Play'))['ok'] and ev.state == 3)
ev.state = 1
ev.calls.clear()
rs = [reply(send(c)) for c in ('Play', 'Pause')]
check('a state the plugin does not know gets no toggle', ev.sets() == [] and all(r['ok'] is False and 'not known' in r['reason'] for r in rs))
ev.state = 3
ev.calls.clear()
send('Next', 'press')
send('Next', 'repeat')
send('Next', 'release')
send('Previous')
time.sleep(0.5)
check('Next once per press, then Previous', [c.rsplit('/', 1)[1] for c in ev.sets()] == ['playNext', 'playLast'])
ev.calls.clear()
send('DirectionDown', 'press')
send('DirectionDown', 'repeat')
send('DirectionDown', 'release')
send('Select', 'press')
send('Select', 'repeat')
check('arrows repeat, Select does not', wait_for(lambda: ev.count('Key.Ok') == 1) and ev.count('Key.Down') == 2)
time.sleep(0.3)
check('... still once', ev.count('Key.Ok') == 1)
ev.text = True
check('a command answered without JSON counts as done', reply(send('ScreenOff'))['ok'] and ev.sets()[-1].endswith('Key.Screen.OFF'))
ev.text = False
ev.calls.clear()
ev.silent.add('playNext')
r = reply(send('Next'))
check('no answer: a failure, and Next is not sent twice', r['ok'] is False and ev.count('playNext') == 1)
ev.silent.clear()
r = reply(send('SetVolume'))
check('SetVolume does not exist', r['ok'] is False and r['reason'] == 'unknown command' and ev.count('Volume') == 0)

print('[*] inputs')
ev.calls.clear()
check('InputOptical', reply(send('InputOptical'))['ok'] and ev.cur == 3 and ev.sets()[-1].endswith('setInputList?tag=SPDIF&index=3'))
check('the input is reported by its name on the device', is_state(app='Optical In'))
check('an external input has no playing state', last()['playing'] is None)
ev.calls.clear()
check('the input in use is not selected again', reply(send('InputOptical'))['ok'] and ev.sets() == [])
ev.inputs[4] = ('TV } ] "Den"', 'RCA')
check('an input by the name it was given', reply(send('Input:TV } ] "Den"'))['ok'] and ev.cur == 4)
check('... reported', is_state(app='TV } ] "Den"'))
ev.inputs[3] = ('RCA', 'SPDIF')
ev.cur = 0
check('an input renamed to the tag of another one does not take its place', reply(send('InputCoax'))['ok'] and ev.cur == 4)
time.sleep(1.2)  # the plugin has seen the switch
ev.inputs[3] = A6[3]
r = reply(send('InputXlr'))
check('an input this model does not have is refused', r['ok'] is False and 'no such input' in r['reason'] and ev.cur == 4)
ev.cur = 0
ev.state = 4
check('a switch made on the device is seen', is_state(app='Local', playing='paused'))
ev.calls.clear()
ev.ignore['setInputList'] = 1
reply(send('InputArc'))
check('an input switch the device ignores is sent once more', wait_for(lambda: ev.cur == 5, 4) and ev.count('setInputList') == 2)
time.sleep(1.2)
ev.calls.clear()
ev.ignore['setInputList'] = 9
reply(send('InputBluetooth'))
time.sleep(3)
check('... and not over and over', ev.count('setInputList') == 2 and p.logged('did not switch to BT'))
ev.ignore.clear()
EXTRA.append({'id': '8', 'name': 'BR', 'plugin': 'eversolo', 'stateSource': 'plugin', 'config': {'host': '127.0.0.1', 'port': a10.port}})
check('a second device joins', is_state(dev='8', available=True))
check('the same input has its own index on another model', reply(send('InputCoax', dev='8', to=a10))['ok'] and a10.cur == 5
      and reply(send('InputXlr', dev='8', to=a10))['ok'] and a10.cur == 10)
check('both devices are in one report', {s['device'] for s in reports[-1]['states']} == {'7', '8'})

print('[*] power')
ev.cur = 0
ev.calls.clear()
check('PowerOff', reply(send('PowerOff'))['ok'] and ev.sets()[-1].endswith('setPowerOption?tag=poweroff'))
ev.stop()
check('off is reported unavailable', is_state(available=False))
check('the other device stays', last('8')['available'] is True)
time.sleep(1.6)
t = time.time()
r = reply(send('Next'))
check('a key to a device that is off fails within a second', r['ok'] is False and r['reason'] == 'offline' and time.time() - t < 1)
hole = socket.socket()  # takes no connection and refuses none, like the address of a device that is off
hole.bind(('127.0.0.1', 0))
hole.listen(0)
fill = [socket.socket() for _ in range(3)]
for s in fill:
    s.setblocking(False)
    s.connect_ex(hole.getsockname())
t = time.time()
rs = [reply(send('Next', dev='10', port=hole.getsockname()[1])) for _ in range(5)]
check('five keys to it wait for one connection attempt, not five', all(r['reason'] == 'offline' for r in rs) and time.time() - t < 1.2)
check('PowerOn', reply(send('PowerOn'))['ok'])
check('... wakes the learned MAC, broadcast and to the device itself',
      wait_for(lambda: len(unicast) == 3 and len(broadcast) == 3) and all(unicast + broadcast))
check('an input chosen while it starts is accepted', reply(send('InputUsb'))['ok'])
reply(send('InputOptical'))
ev.calls.clear()
ev.starting = {'/ZidooMusicControl/'}
ev.start()
wait_for(lambda: ev.count('getState') >= 1, 3)
check('a device whose player is not up yet is not available', last()['available'] is False and p.logged('waits for the device to start'))
ev.starting = {'getInputAndOutputList'}
wait_for(lambda: ev.count('getInputAndOutputList') >= 2, 4)
ev.starting = set()
check('... and selected once the player is up, the last one only', wait_for(lambda: ev.cur == 3, 5) and ev.count('setInputList') == 1)
check('available again', is_state(available=True, app='Optical In'))
ev.cur, ev.state = 0, 3
is_state(app='Local', playing='playing')
ev.calls.clear()
ev.silent.add('setPowerOption')
check('PowerOff without an answer counts as done', reply(send('PowerOff'))['ok'] and ev.count('setPowerOption') == 1)
ev.silent.clear()
ev.stop()
is_state(available=False)
reply(send('PowerOn'))
reply(send('InputUsb'))
time.sleep(6.5)  # over WAKE_MS
ev.state = 0
k = len(reports)
ev.start()
is_state(available=True)
back = [s for r in reports[k:] for s in r['states'] if s['device'] == '7' and s['available']]
check('after a start nothing of the state before it is reported', back[0]['playing'] == 'idle')
time.sleep(1.5)
check('an input for a device that did not start in time is dropped', ev.cur == 0 and p.logged('did not start: input USB dropped'))
unicast.clear()
r = reply(send('PowerOn', dev='9', host='127.0.0.3'))
check('PowerOn without a MAC address says so', r['ok'] is False and 'no MAC address' in r['reason'] and not unicast)
check('PowerOn with the MAC from the settings', reply(send('PowerOn', dev='9', host='127.0.0.3', mac=MAC.replace(':', '-')))['ok'])

print('[*] report rate')
gaps = [b['at'] - a['at'] for a, b in zip(reports, reports[1:])]
check('never more than one report a second', min(gaps) > 1)
k, t = len(reports), time.time()
wait_for(lambda: len(reports) >= k + 2, 12)
check('a heartbeat without a change', len(reports) >= k + 2)
DEV['stateSource'] = 'assumed'
check('a device that no longer reports is left out', wait_for(lambda: '7' not in {s['device'] for s in reports[-1]['states']}, 8))
check('SIGTERM ends it cleanly', p.stop() == 0)

print('%d failure(s)' % len(failures))
sys.exit(1 if failures else 0)
