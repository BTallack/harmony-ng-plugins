#!/usr/bin/env python3
"""sonos-upnp against a fake Sonos (UPnP SOAP over HTTP on 127.0.0.1, a free port). The plugin
is built with -DSONOS_TIMEOUT_MS=1000 -DSSDP_ADDR='"127.0.0.1"' -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600
-include scripts/slow_resolve.h -DPLG_RESOLVE=slow_resolve. Usage: test_fake_sonos.py <bin> <work>"""
import http.server, json, os, re, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]


class Sonos:
    lock = threading.Lock()
    calls = []             # (action, args dict)
    volume, mute, state, reltime, duration = 20, 0, 'PLAYING', '0:00:10', '0:03:33'
    delay = 0.0            # seconds before each answer
    silent = False         # accept and never answer
    arc_master_read = False  # the speaker answers GetVolume(Master) too (the real Arc does, checked on a real Arc)
    arc = False            # refuses SetRelativeVolume (803) like the Arc; GetVolume(Master) answers 402 unless arc_master_read

    @classmethod
    def take(cls):
        with cls.lock:
            c, cls.calls = cls.calls, []
        return c


class H(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0))).decode()
        action = self.headers.get('SOAPACTION', '').strip('"').split('#')[-1]
        args = dict(re.findall(r'<(\w+)>([^<]*)</\1>', body))
        if Sonos.silent:
            time.sleep(3)
            return
        time.sleep(Sonos.delay)
        out = ''
        fault = None
        with Sonos.lock:
            if action != 'GetZoneGroupState':  # the group layout: tested in test_household
                Sonos.calls.append((action, args))
            if Sonos.arc and action == 'SetRelativeVolume':
                fault = 803
            elif Sonos.arc and action == 'GetVolume':
                if args.get('Channel') == 'LF' or Sonos.arc_master_read:
                    out = '<CurrentVolume>%d</CurrentVolume>' % Sonos.volume
                else:
                    fault = 402
            elif action == 'SetRelativeVolume':
                Sonos.volume = max(0, min(100, Sonos.volume + int(args['Adjustment'])))
                out = '<NewVolume>%d</NewVolume>' % Sonos.volume
            elif action == 'SetVolume':
                Sonos.volume = int(args['DesiredVolume'])
            elif action == 'GetMute':
                out = '<CurrentMute>%d</CurrentMute>' % Sonos.mute
            elif action == 'SetMute':
                Sonos.mute = int(args['DesiredMute'])
            elif action == 'GetTransportInfo':
                out = '<CurrentTransportState>%s</CurrentTransportState>' % Sonos.state
            elif action == 'GetPositionInfo':
                out = '<Track>1</Track><TrackDuration>%s</TrackDuration><RelTime>%s</RelTime>' % (
                    Sonos.duration, Sonos.reltime)
            elif action == 'Seek':
                Sonos.reltime = args['Target']
            elif action == 'Play':
                Sonos.state = 'PLAYING'
            elif action == 'Pause':
                Sonos.state = 'PAUSED_PLAYBACK'
        if fault:
            data = ('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><s:Fault>'
                    '<detail><UPnPError><errorCode>%d</errorCode></UPnPError></detail></s:Fault></s:Body>'
                    '</s:Envelope>' % fault).encode()
            self.send_response(500)
            self.send_header('Content-Length', str(len(data)))
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(data)
            return
        data = ('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:%sResponse>%s'
                '</u:%sResponse></s:Body></s:Envelope>' % (action, out, action)).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *a):
        pass


srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
srv.daemon_threads = True
threading.Thread(target=srv.serve_forever, daemon=True).start()
os.makedirs(WORK, exist_ok=True)
hub_sock = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_sock):
    os.unlink(hub_sock)
rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
rx.bind(hub_sock)
replies = {}


def listen():
    while True:
        d = json.loads(rx.recv(8192))
        replies.setdefault(d.get('id'), []).append(d)


threading.Thread(target=listen, daemon=True).start()
p = Plugin(BIN, WORK, 'sonos-upnp', {'HARMONY_HUB_SOCKET': hub_sock})
cfg = {'host': '127.0.0.1', 'port': srv.server_address[1], 'volume_step': 2, 'hold_step': 2}


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


def secs(t):
    h, m, s = map(int, t.split(':'))
    return h * 3600 + m * 60 + s


def seeks(c):
    return [a['Target'] for n, a in c if n == 'Seek']


def answer(command, action='tap', ok=True, reason='', config=None, **f):
    """The plugin's one answer to a command with an id is this one"""
    answer.n += 1
    i = 'r%d' % answer.n
    p.send(command, action, id=i, config=cfg if config is None else config, **f)
    wait_for(lambda: i in replies)
    time.sleep(0.05)
    got = replies.get(i, [])
    return len(got) == 1 and got[0]['ok'] is ok and reason in got[0].get('reason', '') and bool(got[0].get('reason')) != ok


answer.n = 0


def settle(t=0.4):
    time.sleep(t)
    return Sonos.take()


try:
    # 1. tap VolumeUp: one SetRelativeVolume +2
    p.send('VolumeUp', config=cfg)
    c = settle()
    check('tap VolumeUp -> one SetRelativeVolume +2', c == [('SetRelativeVolume', {
        'InstanceID': '0', 'Channel': 'Master', 'Adjustment': '2'})])

    # 2. held with a slow speaker: total +12 in fewer than 6 requests
    Sonos.delay = 0.5
    v0 = Sonos.volume
    p.send('VolumeUp', 'press', config=cfg)
    for _ in range(5):
        time.sleep(0.3)
        p.send('VolumeUp', 'repeat', config=cfg)
    p.send('VolumeUp', 'release', config=cfg)
    wait_for(lambda: Sonos.volume - v0 >= 12, 5)
    c = settle(1.2)
    check('held VolumeUp, slow speaker -> +12 total (got %+d)' % (Sonos.volume - v0), Sonos.volume - v0 == 12)
    check('held VolumeUp, slow speaker -> coalesced into < 6 requests (got %d)' % len(c), 0 < len(c) < 6)
    Sonos.delay = 0.0

    # VolumeDown with other steps from the config
    p.send('VolumeDown', 'press', config=dict(cfg, volume_step=3, hold_step=1))
    time.sleep(0.4)
    p.send('VolumeDown', 'repeat', config=dict(cfg, volume_step=3, hold_step=1))
    c = settle()
    check('VolumeDown press then repeat -> -3 then -1', [a['Adjustment'] for _, a in c] == ['-3', '-1'])

    # 3. stale repeat dropped
    p.send('VolumeUp', 'repeat', ts=mono_ms() - 1500, config=cfg)
    check('repeat 1500 ms old -> dropped', settle() == [])

    # 4. PlayPause by transport state
    for st, want in (('PLAYING', 'Pause'), ('PAUSED_PLAYBACK', 'Play'), ('STOPPED', 'Play')):
        Sonos.state = st
        p.send('PlayPause', config=cfg)
        c = settle()
        check('PlayPause while %s -> %s' % (st, want), [a for a, _ in c] == ['GetTransportInfo', want])

    # 5. MuteToggle flips each press, once per held button
    Sonos.mute = 0
    p.send('MuteToggle', config=cfg)
    settle()
    check('MuteToggle -> muted', Sonos.mute == 1)
    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('MuteToggle', a, config=cfg)
    c = settle()
    check('held MuteToggle -> flips once', Sonos.mute == 0 and [a for a, _ in c] == ['GetMute', 'SetMute'])

    # 6. press then repeat on Next: one Next
    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('Next', a, config=cfg)
    check('held Next -> one Next', [a for a, _ in settle()] == ['Next'])

    p.send('SetVolume', value=30, config=cfg)
    c = settle()
    check('SetVolume 30 -> DesiredVolume 30', c and c[0][1].get('DesiredVolume') == '30' and Sonos.volume == 30)
    p.send('DefaultVolume', config=dict(cfg, default_volume=25))
    c = settle()
    check('DefaultVolume -> SetVolume to default_volume 25 on Master',
          c and c[0][0] == 'SetVolume' and c[0][1].get('DesiredVolume') == '25' and c[0][1].get('Channel') == 'Master'
          and Sonos.volume == 25)
    p.send('DefaultVolume', config=dict(cfg, default_volume=60, max_volume=40))
    settle()
    check('DefaultVolume above max_volume stops at max_volume (got %d)' % Sonos.volume, Sonos.volume == 40)
    Sonos.reltime = '0:00:02'
    for cmd in ('MuteOn', 'Stop', 'Previous'):
        p.send(cmd, config=cfg)
    check('MuteOn, Stop, Previous queued in order', [a for a, _ in settle()] == ['SetMute', 'Stop', 'GetPositionInfo', 'Previous'])

    # Previous: restart the track after 3 s of it, else the previous track
    for rel, want in (('0:00:10', 'Seek'), ('1:02:03', 'Seek'), ('0:00:03', 'Previous'), ('NOT_IMPLEMENTED', 'Previous')):
        Sonos.reltime = rel
        for a in ('press', 'repeat', 'release'):
            p.send('Previous', a, config=cfg)
        c = settle()
        check('held Previous at %s -> one %s' % (rel, want), [a for a, _ in c] == ['GetPositionInfo', want]
              and (want != 'Seek' or c[1][1].get('Target') == '0:00:00'))

    # Seek by seek_step on the arrows; repeats seek again
    Sonos.reltime = '0:00:10'
    p.send('SeekForward', config=cfg)
    check('SeekForward at 0:00:10 -> Seek 0:00:20', seeks(settle()) == ['0:00:20'])
    Sonos.reltime = '0:00:05'
    p.send('SeekBack', config=cfg)
    check('SeekBack at 0:00:05 -> Seek 0:00:00', seeks(settle()) == ['0:00:00'])
    Sonos.reltime = '0:03:30'
    p.send('SeekForward', config=cfg)
    check('SeekForward near the end -> stops 1 s before it', seeks(settle()) == ['0:03:32'])
    Sonos.reltime = '0:01:00'
    p.send('SeekForward', 'press', config=dict(cfg, seek_step=15))
    for _ in range(3):
        time.sleep(0.3)
        p.send('SeekForward', 'repeat', config=dict(cfg, seek_step=15))
    p.send('SeekForward', 'release', config=dict(cfg, seek_step=15))
    c = settle(0.6)
    check('held SeekForward, seek_step 15 -> +60 s (at %s)' % Sonos.reltime, Sonos.reltime == '0:02:00')
    Sonos.reltime = 'NOT_IMPLEMENTED'
    p.send('SeekForward', config=cfg)
    check('SeekForward on a stream -> no Seek, logged', not seeks(settle()) and p.logged('nothing to seek in'))

    # Rewind / FastForward: tap skips, held seeks instead
    Sonos.reltime = '0:01:00'
    p.send('FastForward', config=cfg)
    check('tap FastForward -> Next', [a for a, _ in settle()] == ['Next'])
    p.send('FastForward', 'press', config=cfg)
    time.sleep(0.1)
    p.send('FastForward', 'release', config=cfg)
    check('quick press FastForward -> one Next, no seek', [a for a, _ in settle()] == ['Next'])
    p.send('Rewind', 'press', config=cfg)
    p.send('Rewind', 'release', config=cfg)
    check('quick press Rewind at 0:01:00 -> restart the track', seeks(settle()) == ['0:00:00'])
    Sonos.reltime = '0:01:00'
    p.send('FastForward', 'press', config=cfg)
    for _ in range(4):
        time.sleep(0.3)
        p.send('FastForward', 'repeat', config=cfg)
    p.send('FastForward', 'release', config=cfg)
    c = settle(0.6)
    check('held FastForward -> +40 s, no Next (at %s)' % Sonos.reltime,
          Sonos.reltime == '0:01:40' and 'Next' not in [a for a, _ in c])
    p.send('Rewind', 'press', config=cfg)
    for _ in range(2):
        time.sleep(0.3)
        p.send('Rewind', 'repeat', config=cfg)
    p.send('Rewind', 'release', config=cfg)
    c = settle(0.6)
    check('held Rewind -> -20 s, no Previous (at %s)' % Sonos.reltime,
          Sonos.reltime == '0:01:20' and 'Previous' not in [a for a, _ in c])
    p.send('FastForward', 'press', config=cfg)
    check('FastForward press, release lost -> Next after the deadline', [a for a, _ in settle(1.0)] == ['Next'])
    p.send('FastForward', 'repeat', config=cfg)
    c = settle(1.0)
    check('repeat with its press lost -> seeks, never skips', 'Next' not in [a for a, _ in c] and len(seeks(c)) == 1)

    # 7. speaker not answering: timeout logged, datagrams still received, recovers after
    Sonos.silent = True
    p.send('VolumeUp', config=cfg)
    for _ in range(20):
        p.send('VolumeUp', 'repeat', config=cfg)
    check('no answer -> nothing logged as a timeout before it', not p.logged('timed out'))
    check('no answer -> timeout logged', wait_for(lambda: p.logged('timed out waiting for an answer'), 3))
    time.sleep(0.3)
    check('no answer -> held steps dropped, not replayed', not Sonos.take())
    Sonos.silent = False
    Sonos.take()
    p.send('Next', config=cfg)
    check('after the timeout -> still receiving, Next sent', [a for a, _ in settle()] == ['Next'])
    check('still running', p.proc.poll() is None)

    # Steps that wait when a newer command overrides them
    def behind_mute(*cmds):
        """The requests that cmds give, sent while a MuteOn is in flight"""
        settle()
        Sonos.volume, Sonos.reltime, Sonos.delay = 10, '0:01:00', 0.4
        p.send('MuteOn', config=cfg)
        time.sleep(0.15)
        for cmd, f in cmds:
            p.send(cmd, **dict({'config': cfg}, **f))
        time.sleep(0.8 + 0.4 * 2 * len(cmds))
        Sonos.delay = 0.0
        return [a for a, _ in settle()][1:]

    up, vol20, fwd = ('VolumeUp', {}), ('SetVolume', {'value': 20}), ('SeekForward', {})
    c = behind_mute(up, vol20)
    check('VolumeUp then SetVolume 20 -> 20 (got %d)' % Sonos.volume, Sonos.volume == 20 and c == ['SetVolume'])
    c = behind_mute(up, vol20, up)
    check('VolumeUp after SetVolume 20 still runs -> 22 (got %d)' % Sonos.volume, Sonos.volume == 22)
    c = behind_mute(up, ('SetVolume', {'value': 20, 'config': dict(cfg, group_volume=True)}))
    check("a group's SetVolume keeps the speaker's own steps", c == ['SetGroupVolume', 'SetRelativeVolume'])
    c = behind_mute(up, ('Next', {}))
    check('Next keeps the volume steps', c == ['Next', 'SetRelativeVolume'])
    for cmd in ('Next', 'Stop', 'Favorite1', 'Favorite:Jazz', 'LineIn', 'TV', 'Join:Den', 'Leave', 'FastForward'):
        c = behind_mute(fwd, (cmd, {}))
        check('SeekForward then %s -> no Seek' % cmd, 'Seek' not in c and 'GetPositionInfo' not in c)
    c = behind_mute(fwd, ('Previous', {}))
    check('SeekForward then Previous -> only its own restart', c == ['GetPositionInfo', 'Seek'] and Sonos.reltime == '0:00:00')
    c = behind_mute(('Next', {}), fwd)
    check('SeekForward after Next still runs', c == ['Next', 'GetPositionInfo', 'Seek'])
    c = behind_mute(fwd, vol20)
    check('SetVolume keeps the seek', c == ['SetVolume', 'GetPositionInfo', 'Seek'])

    # A host name whose lookup hangs (slow_resolve.h) holds up no other speaker
    p.send('Next', config=dict(cfg, host='kitchen.example'))
    time.sleep(1)
    t = time.time()
    p.send('Next', config=cfg)
    check('a lookup that hangs -> another speaker is still served',
          wait_for(lambda: Sonos.calls, 12) and time.time() - t < 1.5)
    check('and the name is given up', p.logged("'kitchen.example' is not a speaker"))

    p.send('Nope', config=cfg)
    check('unknown command logged', wait_for(lambda: p.logged('Nope refused: unknown command')))

    # 8. replies to commands with an id
    settle()
    check('no reply to a command without an id', None not in replies and not replies)

    # DefaultVolume without a usable default_volume is refused and sends nothing
    Sonos.volume = 30
    for bad in (dict(cfg), dict(cfg, default_volume=150), dict(cfg, default_volume=-3)):
        check('DefaultVolume with no valid default_volume -> refused', answer('DefaultVolume', ok=False, reason="set the device's Default volume (0-100)", config=bad))
    check('and nothing sent (volume %d)' % Sonos.volume, settle() == [] and Sonos.volume == 30)
    for cmd in ('Next', 'VolumeUp', 'SeekForward', 'MuteOff', 'Rewind', 'Favorite:Jazz'):
        check('%s -> accepted' % cmd, answer(cmd))
    check('press, repeat and release -> accepted', all(answer('FastForward', a) for a in ('press', 'repeat', 'release')))
    check('unknown command -> refused', answer('Nope', ok=False, reason='unknown command'))
    check('Join: with no room -> refused', answer('Join:', ok=False, reason='needs a name'))
    check('Favorite 0 -> refused', answer('Favorite', ok=False, reason='needs a number', value=0))
    check('no host -> refused', answer('Next', ok=False, reason='needs its speaker', config={'port': 1}))
    check('stale repeat -> refused', answer('VolumeUp', 'repeat', ok=False, reason='waited too long', ts=mono_ms() - 1500))
    settle(1)

    Sonos.delay = 0.8  # one in flight, 16 waiting
    check('one command in flight -> accepted', answer('MuteOn'))
    ids = ['q%d' % i for i in range(16)]
    for i in ids:
        p.send('MuteOn', id=i, config=cfg)
    check('no room in the queue -> refused', answer('MuteOff', ok=False, reason='too many commands'))
    check('16 commands wait -> accepted', all(replies.get(i, [{}])[0].get('ok') is True for i in ids))
    Sonos.delay = 0.0
    wait_for(lambda: len(Sonos.calls) >= 17, 5)
    c = settle()
    check('the refused one is not sent', len(c) == 17 and all(a == {'InstanceID': '0', 'Channel': 'Master', 'DesiredMute': '1'}
                                                              for _, a in c))

    Sonos.silent = True
    check('speaker not known to be away -> accepted', answer('MuteOn'))
    time.sleep(1.3)
    t = time.time()
    check('speaker known to be away, still silent -> refused', answer('MuteOn', ok=False, reason='does not answer'))
    check('and within the 2 s the Hub waits (%.1f s)' % (time.time() - t), time.time() - t < 1.95)
    ids = ['h%d' % i for i in range(10)]
    for i in ids:
        p.send('VolumeUp', 'repeat', id=i, config=cfg)
    check('many at once -> one refusal each', wait_for(lambda: all(i in replies for i in ids)) and not time.sleep(0.3)
          and all(len(replies[i]) == 1 and not replies[i][0]['ok'] for i in ids))
    time.sleep(1)
    Sonos.silent = False
    Sonos.take()
    check('it is back -> the first command is accepted', answer('Next'))
    check('and sent', [a for a, _ in settle()] == ['Next'])

    Sonos.volume, cap = 30, dict(cfg, max_volume=30)
    p.send('SetVolume', value=30, config=cap)
    settle()
    Sonos.silent = True
    p.send('MuteOn', config=cfg)
    time.sleep(1.3)
    Sonos.silent = False
    Sonos.take()
    check('back, a command with nothing to send -> accepted', answer('VolumeUp', config=cap) and settle() == [])

    gone = dict(cfg, host='127.0.0.2')  # refused or no answer
    p.send('Next', config=gone)
    check('second speaker away', wait_for(lambda: p.logged('127.0.0.2 not answering'), 4))
    Sonos.delay = 0.8
    for _ in range(4):
        p.send('MuteOn', config=cfg)
    check('command behind a busy speaker, its own away -> refused', answer('Next', ok=False, reason='does not answer', config=gone))
    check('and dropped, not run later', p.logged('127.0.0.2 not answering, 1 waiting'))
    Sonos.delay = 0.0
    wait_for(lambda: len(Sonos.calls) >= 4, 5)
    check("the busy speaker's commands go on", [a for a, _ in settle()] == ['SetMute'] * 4)

    # Last, because the plugin remembers a speaker that refuses SetRelativeVolume (Arc) for the rest of the run:
    # the volume is read and set instead, and sent that way from then on
    Sonos.arc = True
    Sonos.volume = 20
    Sonos.take()
    p.send('VolumeUp', config=cfg)
    c = settle()
    check('Refuses relative and the Master read: read on LF, set +2 on Master',
          [a for a, _ in c] == ['SetRelativeVolume', 'GetVolume', 'GetVolume', 'SetVolume'] and
          [x[1]['Channel'] for x in c[1:3]] == ['Master', 'LF'] and
          c[3][1] == {'InstanceID': '0', 'Channel': 'Master', 'DesiredVolume': '22'})
    p.send('VolumeDown', config=cfg)
    c = settle()
    check('Arc: next VolumeDown skips the refused call, volume 22 -> 20',
          [a for a, _ in c] == ['GetVolume', 'GetVolume', 'SetVolume'] and Sonos.volume == 20)
    Sonos.arc_master_read = True
    Sonos.take()
    p.send('VolumeUp', config=cfg)
    c = settle()
    check('Arc (Master read works): read and set on Master only',
          [(a, x['Channel']) for a, x in c] == [('GetVolume', 'Master'), ('SetVolume', 'Master')] and Sonos.volume == 22)
    Sonos.arc_master_read = False
    Sonos.volume = 1
    p.send('VolumeDown', config=cfg)
    settle()
    check('Arc: VolumeDown at 1 stops at 0 (got %d)' % Sonos.volume, Sonos.volume == 0)
    Sonos.arc = False
    Sonos.volume = 20
    Sonos.take()

finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
print('sonos-upnp fake Sonos: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
