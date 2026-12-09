#!/usr/bin/env python3
"""sonos-upnp against a fake Sonos (UPnP SOAP over HTTP on 127.0.0.1, a free port). The plugin
is built with -DSONOS_TIMEOUT_MS=1000. Usage: test_fake_sonos.py <bin> <work>"""
import http.server, os, re, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]


class Sonos:
    lock = threading.Lock()
    calls = []             # (action, args dict)
    volume, mute, state, reltime, duration = 20, 0, 'PLAYING', '0:00:10', '0:03:33'
    delay = 0.0            # seconds before each answer
    silent = False         # accept and never answer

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
        with Sonos.lock:
            if action != 'GetZoneGroupState':  # the group layout: tested in test_household
                Sonos.calls.append((action, args))
            if action == 'SetRelativeVolume':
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
p = Plugin(BIN, WORK, 'sonos-upnp')
cfg = {'host': '127.0.0.1', 'port': srv.server_address[1], 'volume_step': 2, 'hold_step': 2}


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


def secs(t):
    h, m, s = map(int, t.split(':'))
    return h * 3600 + m * 60 + s


def seeks(c):
    return [a['Target'] for n, a in c if n == 'Seek']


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

    p.send('Nope', config=cfg)
    check('unknown command logged', wait_for(lambda: p.logged("unknown command 'Nope'")))
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
print('sonos-upnp fake Sonos: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
