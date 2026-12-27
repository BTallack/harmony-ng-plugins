#!/usr/bin/env python3
"""sonos-upnp device state: a fake Hub (its device list on 127.0.0.1:18089 and its report socket)
and two fake speakers. The plugin is built with -DSONOS_TIMEOUT_MS=1000 -DHUB_API_PORT=18089
-DSTATE_POLL_MS=800 -DSTATE_HEARTBEAT_MS=3000 -DINVENTORY_MS=1500 and discovery on an unused
port. Usage: test_state.py <bin> <work>"""
import http.server, json, os, re, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT = 18089


def serve(port, handler):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def reply(self):
            n = int(self.headers.get('Content-Length') or 0)
            code, body = handler(self.path, self.headers, self.rfile.read(n).decode())
            body = body.encode()
            self.send_response(code)
            if port == HUB_PORT:
                self.send_header('X-Note', '{"[')  # not a part of the list
            if port == HUB_PORT and self.request_version == 'HTTP/1.1':  # a Hub that chunks for who can read it
                self.send_header('Transfer-Encoding', 'chunked')
                body = b''.join(b'%x\r\n%s\r\n' % (len(body[i:i + 7]), body[i:i + 7]) for i in range(0, len(body), 7)) + b'0\r\n\r\n'
            else:
                self.send_header('Content-Length', str(len(body)))
            self.send_header('Connection', 'close')
            self.end_headers()
            try:
                self.wfile.write(body)
            except OSError:
                pass  # the plugin dropped a state read for a key press
        do_GET = do_POST = reply

        def log_message(self, *a):
            pass
    srv = http.server.ThreadingHTTPServer(('127.0.0.1', port), H)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


class Speaker:
    """No group layout (GetZoneGroupState is refused): the plugin talks to it directly"""

    def __init__(self):
        self.calls, self.delay, self.refuse = [], 0, ()
        self.volume, self.mute, self.state = 24, 0, 'PLAYING'
        self.uri, self.track = 'x-rincon-queue:RINCON_A#0', 'x-sonos-spotify:spotify%3atrack%3a1?sid=12&amp;flags=8224'
        self.media_md = ''
        self.track_md = ''
        self.rel_time = 'NOT_IMPLEMENTED'
        self.duration = 'NOT_IMPLEMENTED'
        self.port = serve(0, self.answer).server_address[1]

    def answer(self, path, headers, body):
        action = headers['SOAPACTION'].split('#')[1].strip('"')
        self.calls.append(action)
        if self.delay and action.startswith('Get'):
            time.sleep(self.delay)
        if action == 'GetZoneGroupState' or action in self.refuse:
            return 500, '<s:Envelope><errorCode>501</errorCode></s:Envelope>'
        if action == 'SetRelativeVolume':
            self.volume += int(re.search(r'<Adjustment>(-?\d+)', body).group(1))
        out = {'GetTransportInfo': '<CurrentTransportState>%s</CurrentTransportState>' % self.state,
               'GetVolume': '<CurrentVolume>%d</CurrentVolume>' % self.volume,
               'GetGroupVolume': '<CurrentVolume>55</CurrentVolume>',
               'GetMute': '<CurrentMute>%d</CurrentMute>' % self.mute,
               'GetGroupMute': '<CurrentMute>1</CurrentMute>',
               'SetRelativeVolume': '<NewVolume>%d</NewVolume>' % self.volume,
               'GetMediaInfo': '<CurrentURI>%s</CurrentURI><CurrentURIMetaData>%s</CurrentURIMetaData>' % (self.uri, self.media_md),
               'GetPositionInfo': '<TrackURI>%s</TrackURI><TrackDuration>%s</TrackDuration><RelTime>%s</RelTime><TrackMetaData>%s</TrackMetaData>' % (
                   self.track, self.duration, self.rel_time, self.track_md)}.get(action, '')
        return 200, '<s:Envelope><s:Body>%s</s:Body></s:Envelope>' % out


A, B = Speaker(), Speaker()


def dev(i, port, source='plugin', plugin='sonos-upnp', first=False, **cfg):
    d = {'id': i, 'name': 'Sonos {[ "x" \\', 'plugin': plugin,
         'powerOnSequence': [{'command': 'x', 'config': {'host': 'wrong'}}],
         'config': dict({'host': '127.0.0.1', 'port': port}, **cfg),
         'commands': [{'name': 'C%d' % n, 'keyCode': 'PLUGIN:sonos-upnp:}]"' + 'x' * 300} for n in range(300)]}
    if source:
        d['stateSource'] = source
    if first:  # its config before its own fields, with keys of the same names
        c = dict({'id': 'wrong', 'plugin': 'wrong', 'stateSource': 'wrong'}, **d.pop('config'))
        d = dict({'config': c}, **d)
    return d


devices = [dev('1', 1, source=None), dev('2', 1, plugin='roku-ecp'), dev('7', A.port)]
hub_code, gets, pretty = [503], [], [False]


def hub(path, headers, body):
    gets.append(path)
    if path == '/api/status':
        return 200, json.dumps({'capabilities': []})
    if pretty[0]:
        return 200, json.dumps({'a': {'b': {'c': {}}}, 'devices': devices}, indent='\t', separators=(',', ' :\r\n ')).replace('\n', '\r\n')
    return hub_code[0], json.dumps({'devices': devices, 'commandPorts': 1}) if hub_code[0] == 200 else '{"ok": false}'


serve(HUB_PORT, hub)
os.makedirs(WORK, exist_ok=True)
hub_sock = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_sock):
    os.unlink(hub_sock)
rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
rx.bind(hub_sock)
reports = []     # (time, state report)
np_reports = []  # (time, now_playing report)


def listen():
    while True:
        msg = json.loads(rx.recv(8192))
        now = time.time()
        if 'now_playing' in msg:
            np_reports.append((now, msg))
        else:
            reports.append((now, msg))


threading.Thread(target=listen, daemon=True).start()


def state(i):
    for d in reports[-1][1]['states'] if reports else []:
        if d['device'] == i:
            return d
    return {}


def becomes(i, timeout=5, **want):
    return wait_for(lambda: all(state(i).get(k, 'missing') == v for k, v in want.items()) and bool(state(i)), timeout)


p = Plugin(BIN, WORK, 'sonos-upnp', {'HARMONY_HUB_SOCKET': hub_sock})
cfg_a, cfg_b = ({'host': '127.0.0.1', 'port': s.port} for s in (A, B))
try:
    wait_for(lambda: gets)
    hub_code[0] = 200
    check('device list refused at the start -> asked again, state reported before any key',
          becomes('7', 9, available=True, power='on', volume=0.24, muted=False, playing='playing', app='Spotify'))
    check('input is null', state('7').get('input', 'missing') is None)
    check('older Hub without device_state_media omits media fields',
          all(k not in state('7') for k in ('title', 'artist', 'album', 'elapsed', 'duration')))
    check('only the device with State source "plugin" of this plugin', [d['device'] for d in reports[-1][1]['states']] == ['7'])
    check('reporter is the plugin id', reports[-1][1]['reporter'] == 'sonos-upnp')
    check('no host field in state report', all('host' not in d for d in reports[-1][1]['states']))
    check('no separate now_playing datagram', not np_reports)

    A.state, A.mute, A.volume = 'PAUSED_PLAYBACK', 1, 100
    check('paused, muted, volume 100', becomes('7', playing='paused', muted=True, volume=1.0))
    A.state, A.uri, A.volume = 'STOPPED', 'x-sonos-htastream:RINCON_A:spdif', 5
    check('stopped, TV, volume 5', becomes('7', playing='idle', app='TV', volume=0.05))
    A.uri = 'x-sonosapi-stream:s1?sid=254&amp;flags=8224'
    check('radio -> its service', becomes('7', app='TuneIn'))
    A.uri = 'x-new-kind:abc'
    check('a source it does not know -> null', becomes('7', app=None))
    A.refuse = ('GetVolume', 'GetMute')
    check('an answer it cannot read -> null, the rest reported', becomes('7', volume=None, muted=None, available=True))
    A.refuse = ()
    becomes('7', volume=0.05)

    n = len(reports)
    time.sleep(3.6)
    check('nothing changed -> only the heartbeat (%d)' % (len(reports) - n), 1 <= len(reports) - n <= 2)

    n = len(A.calls)
    p.send('VolumeUp', config=cfg_a)
    check('a key changes the state -> reported', becomes('7', volume=0.07))

    devices.append(dev('9', B.port, first=True, group_volume=True))
    check('a device added on the Hub -> reported, group volume and mute', becomes('9', volume=0.55, muted=True))
    check('both devices in one report', bool(state('7')))
    pretty[0] = True
    devices.append(dev('11', B.port))
    check('a device list with line breaks and tabs is read the same', becomes('11', volume=0.24) and
          bool(state('7')) and bool(state('9')))
    devices.pop()
    pretty[0] = False
    wait_for(lambda: not state('11'))
    big = dict({'notes': 'n' * 5000}, **dev('13', B.port))  # its own fields alone fill the buffer
    devices.insert(2, big)
    check('a device too large to read -> logged and skipped, the others still read',
          wait_for(lambda: p.logged('too large to read'), 5) and not state('13') and bool(state('7')) and bool(state('9')))
    devices.remove(big)

    # A state read must not hold up a key, here with a speaker that answers reads slowly
    B.delay = 0.9
    wait_for(lambda: B.calls[-1].startswith('Get') and not time.sleep(0.2))
    slow = []
    for _ in range(6):
        n, t = A.calls.count('SetRelativeVolume'), time.time()
        p.send('VolumeUp', config=cfg_a)
        wait_for(lambda: A.calls.count('SetRelativeVolume') > n)
        slow.append(time.time() - t)
        time.sleep(0.25)
    check('keys do not wait for a slow state read (%.2f s at most)' % max(slow), max(slow) < 0.4)
    B.delay = 3
    check('a speaker that does not answer -> not available, power unknown',
          becomes('9', 12, available=False, power='unknown', volume=None, playing=None))
    check('the other speaker is still reported', state('7').get('available') is True)
    B.delay = 0
    check('it answers again -> available', becomes('9', 9, available=True, volume=0.55))

    devices[:] = devices[:2]
    check('State source taken away -> an empty report', wait_for(lambda: reports[-1][1]['states'] == [], 5))
    time.sleep(1)
    A.calls, B.calls = [], []
    time.sleep(2)
    check('and the speakers are left alone', A.calls == [] and B.calls == [])

    seqs = [r['seq'] for _, r in reports]
    gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
    check('seq rises, one session', seqs == sorted(set(seqs)) and len({r['session'] for _, r in reports}) == 1)
    check('never more than one report a second (%.2f s)' % min(gaps), min(gaps) > 1.1)
    check('no separate now_playing datagrams sent', not np_reports)
finally:
    check('clean stop', p.stop() == 0)

A.calls = []
devices.append(dev('7', A.port))
gets.clear()
p = Plugin(BIN, WORK, 'sonos-upnp')
time.sleep(2)
check('a Hub that takes no reports -> no device list read, no state reads', not gets and A.calls == [])
p.stop()
if failures:
    print(open(os.path.join(WORK, 'plugin.log')).read()[-3000:])
sys.exit(1 if failures else 0)
