#!/usr/bin/env python3
"""samsung-soundbar against fake_soundbar (DTLS-PSK CoAP on 127.0.0.1). The tests are in five parts that
run side by side, each with its own fake bar, Hub and ports, so part N needs a plugin built with
-DSB_SRC_BASE=60N00 -DSB_RES_PORT=25683+N -DHUB_API_PORT=18089+N -DSB_IDLE_MS=5000 -DSB_RETRY_MS=4000
-DINVENTORY_MS=700 (scripts/run_host_tests.sh). fake_soundbar.c is built next to it; host names come from
files (test_resolve.h).
Usage: test_fake_soundbar.py <plugin bin> <work> <part, 1 to 5>"""
import http.server, json, os, queue, shutil, signal, socket, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK, PART = sys.argv[1], sys.argv[2], int(sys.argv[3])
FAKE = os.path.join(os.path.dirname(os.path.abspath(BIN)), 'fake_soundbar')
PORT, RES_PORT, API_PORT, SRC_PORT = 25879 + 10 * PART, 25683 + PART, 18089 + PART, 60001 + 100 * PART
IDENTITY = '01234567-89ab-cdef-0123-456789abcdef'
PSK = '00112233445566778899aabbccddeeff'
AUDIO, SWITCH = '/sec/networkaudio/audio', '/sec/networkaudio/switch/binary'
MODE = '/sec/networkaudio/mode'
STATE = ['GET %s' % x for x in (SWITCH, MODE, AUDIO)]   # one read of the bar's state
STEP = '/sec/networkaudio/volumeUpDown'

lines = queue.Queue()


def start_fake(port, res=(str(RES_PORT),)):
    f = subprocess.Popen([FAKE, str(port), PSK, *res], stdout=subprocess.PIPE, text=True)
    threading.Thread(target=lambda: [lines.put(l.strip()) for l in f.stdout], daemon=True).start()
    assert lines.get(timeout=5) == 'listening'
    return f


fake = start_fake(PORT)


def events(wait=0.6, most=None):
    """What the fake soundbar logged until it was quiet for `wait` seconds, or for `most` seconds
    in all (the plugin's idle reads never leave it quiet for long)"""
    out, end = [], time.time() + (most or 8)
    while time.time() < end:
        try:
            out.append(lines.get(timeout=min(wait, max(0.01, end - time.time()))))
        except queue.Empty:
            if not most:
                break
    return out


def requests(ev):
    return [e for e in ev if e.startswith(('GET ', 'POST '))]


# a short path to WORK: the socket path (WORK/samsung-soundbar.sock) must fit AF_UNIX's 108 bytes
os.makedirs(WORK, exist_ok=True)
short = tempfile.mkdtemp(prefix='sb')
os.symlink(os.path.abspath(WORK), short + '/w')
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)   # the Hub's side of the state reports
if os.path.exists(short + '/w/hub.sock'):
    os.unlink(short + '/w/hub.sock')
hub.bind(short + '/w/hub.sock')


def reports(secs):
    """The state reports the plugin sent, read for `secs` seconds (they never stop)"""
    out, end = [], time.time() + secs
    while time.time() < end:
        hub.settimeout(max(0.01, end - time.time()))
        try:
            out.append(json.loads(hub.recv(4096)))
        except socket.timeout:
            break
    return out


def reply(id, secs=2):
    """The reply to the command with this id if it came within `secs` seconds, the Hub's limit"""
    end = time.time() + secs
    while time.time() < end:
        for r in reports(min(0.1, max(0.01, end - time.time()))):
            if r.get('id') == id:
                return r
    return None


def reported(want, secs=12):
    """True once a state report is `want`, a list of devices or a test of one"""
    end = time.time() + secs
    while time.time() < end:
        for r in reports(0.1):
            if 'states' in r and (want(r['states']) if callable(want) else r['states'] == want):
                return True
    return False


class HubApi(http.server.BaseHTTPRequestHandler):
    devices = None                 # None: the Hub is not ready

    def do_GET(self):
        ok = self.path == '/api/inventory' and self.devices is not None
        body = json.dumps({'devices': self.devices or []}, indent=1).encode()   # with line breaks, as the Hub's
        self.send_response(200 if ok else 503)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


class HubServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = True


api = HubServer(('127.0.0.1', API_PORT), HubApi)
threading.Thread(target=api.serve_forever, daemon=True).start()


class Bar(Plugin):
    def send(self, command, action='tap', **fields):
        super().send(command, action, **dict({'device_id': '4'}, **fields))


ENV = {'HARMONY_HUB_SOCKET': short + '/w/hub.sock', 'SB_TEST_NAMES': short}
p = Bar(BIN, short + '/w', 'samsung-soundbar', ENV)
cfg = {'host': '127.0.0.1', 'port': PORT, 'identity': IDENTITY, 'psk': PSK}


def device(id, inputs=None, source='plugin', **conf):
    return {'id': id, 'name': 'Bar {"', 'plugin': 'samsung-soundbar', 'stateSource': source, 'config': dict(cfg, **conf),
            'inputs': inputs, 'commands': [{'name': 'InputHDMI1', 'keyCode': 'PLUGIN:samsung-soundbar:InputHDMI1'}]}
other = {'id': '1', 'name': 'TV', 'plugin': 'lg-webos', 'stateSource': 'plugin', 'config': {'host': '127.0.0.1'},
         'inputs': [{'name': 'Wrong', 'command': 'InputHDMI2'}]}


def ready():
    """A session, and the state read and reported"""
    p.send('PowerOn', config=cfg)
    reported(lambda st: st[0]['available'])


def commands():
    p.send('PowerOn', id='1', config=cfg)
    ev = events()
    check('a command the bar took is answered ok', reply('1') == {'id': '1', 'ok': True})
    check('the first command opens a session from the fixed source port',
          'handshake from port %d' % SRC_PORT in ev and 'established' in ev)
    check('PowerOn -> switch value=true', requests(ev) == ['POST %s value=true' % SWITCH])

    p.send('PowerOff', config=cfg)
    ev = events()
    check('the session is kept: no new handshake', not any(e.startswith('handshake') for e in ev))
    check('PowerOff -> value=false', requests(ev) == ['POST %s value=false' % SWITCH])
    p.send('PowerToggle', config=cfg)
    check('PowerToggle reads, then writes the opposite',
          requests(events()) == ['GET %s' % SWITCH, 'POST %s value=true' % SWITCH])
    for a in ('repeat', 'release'):
        p.send('PowerOff', a, config=cfg)
    check('a repeat or release of a one-shot command does nothing', requests(events()) == [])

    fake.send_signal(signal.SIGUSR2)   # answers take 300 ms, as on the real bar
    p.send('VolumeUp', 'press', config=cfg)
    time.sleep(0.1)                    # the plugin now waits for the bar; the remote keeps repeating
    for a in ('repeat', 'repeat', 'repeat', 'release'):
        p.send('VolumeUp', a, config=cfg)
    ev = requests(events())
    fake.send_signal(signal.SIGUSR2)
    check('held VolumeUp: a relative step, then the waiting repeats as one write (10 -> 14)',
          ev == ['POST %s volumeUp' % STEP, 'GET %s' % AUDIO, 'POST %s volume=14' % AUDIO])
    check('the combined write is logged with its step count', wait_for(lambda: p.logged('VolumeUp x3')))
    p.send('VolumeDown', 'press', config=cfg)
    check('VolumeDown right after: from the cached volume, no read',
          requests(events(0.3)) == ['POST %s volume=13' % AUDIO])
    fake.send_signal(signal.SIGUSR2)
    p.send('VolumeDown', 'press', config=cfg)
    time.sleep(0.1)
    p.send('VolumeDown', 'repeat', config=cfg)
    p.send('MuteOn', config=cfg)       # queued behind the repeat the plugin reads past
    ev = requests(events())
    fake.send_signal(signal.SIGUSR2)
    check('a command queued behind a held volume key still runs, after it',
          ev == ['POST %s volume=12' % AUDIO, 'POST %s volume=11' % AUDIO, 'POST %s mute=true' % AUDIO])
    p.send('Volume', value=150, config=cfg)
    check('Volume 150 -> clamped to 100', requests(events()) == ['POST %s volume=100' % AUDIO])

    ev = events(3)   # the read comes about 2 s after the command, and refreshes the cache for 2 s
    check('the state is read once, soon after the last command', requests(ev) == STATE)
    p.send('VolumeDown', config=cfg)
    check('one VolumeDown with no cached volume: one relative step, no read',
          requests(events()) == ['POST %s volumeDown' % STEP])
    p.send('Mute', config=cfg)
    check('Mute toggles: reads mute=false, writes mute=true',
          requests(events()) == ['GET %s' % AUDIO, 'POST %s mute=true' % AUDIO])
    p.send('MuteOff', config=cfg)
    check('MuteOff -> mute=false', requests(events()) == ['POST %s mute=false' % AUDIO])
    for cmd, want in (('SoundGame', 'soundmode=game'), ('SoundAdaptive', 'soundmode=adaptive sound'),
                      ('InputHDMI2', 'mode=hdmi2'), ('InputBluetooth', 'mode=bt')):
        p.send(cmd, config=cfg)
        got = requests(events())
        check('%s -> %s' % (cmd, want), len(got) == 1 and got[0].endswith(want))
    p.send('Reboot', id='2', config=cfg)
    check('unknown command: the Hub is told', reply('2') == {'id': '2', 'ok': False, 'reason': 'unknown command'})
    check('unknown command: nothing written, logged',   # the Bluetooth check may read the input
          not any(e.startswith('POST') for e in events()) and wait_for(lambda: p.logged("unknown command 'Reboot'")))

    reports(0.1)
    fake.send_signal(signal.SIGHUP)    # the bar answers this input write, and stays on Bluetooth
    p.send('InputHDMI1', device_id='4', config=cfg)
    ev = requests(events(2.5))
    check('an input the bar did not take is sent again until it shows, then checked once more',
          ev[:5] == ['POST %s mode=hdmi1' % MODE, 'GET %s' % MODE] * 2 + ['GET %s' % MODE]
          and ev.count('POST %s mode=hdmi1' % MODE) == 2)
    check('the resend is logged', p.logged('input is bt, sending hdmi1 again'))
    rep = reports(0.5)
    check('then the state goes to the Hub', len(rep) >= 1 and rep[-1]['reporter'] == 'samsung-soundbar' and rep[-1]['states'] ==
          [{'device': '4', 'available': True, 'power': 'on', 'input': 'HDMI1', 'volume': 0.99, 'muted': False}])
    p.send('PowerOff', device_id='4', config=cfg)
    rep2 = reports(9)
    check('a change is reported, then again while nothing changes; seq rises in one session',
          len(rep2) >= 2 and all(x['states'][0]['power'] == 'off' for x in rep2)
          and [x['seq'] for x in rep2] == list(range(rep[-1]['seq'] + 1, rep[-1]['seq'] + 1 + len(rep2)))
          and {x['session'] for x in rep2} == {rep[-1]['session']})
    events(0.1, most=0.5)
    p.send('InputHDMI2', device_id='4', config=cfg)
    p.send('PowerOff', device_id='4', config=cfg)
    check('PowerOff drops the wanted input: only the state read follows',
          requests(events(3)) == ['POST %s mode=hdmi2' % MODE, 'POST %s value=false' % SWITCH] + STATE)

    reports(0.1)
    fake.send_signal(signal.SIGVTALRM)
    p.send('InputHDMI1', id='7', device_id='4', config=cfg)
    ev = requests(events(1.5))
    check('a refused input: the Hub is told, and it is not sent again',
          [e for e in ev if e.startswith('POST')] == ['POST %s refused' % MODE]
          and {'id': '7', 'ok': False, 'reason': 'device refused the write'} in reports(0.1))
    fake.send_signal(signal.SIGHUP)    # the input is not switched, and then a PowerOff fails
    p.send('InputBluetooth', config=cfg)
    events(0.3)
    fake.send_signal(signal.SIGVTALRM)
    p.send('PowerOff', config=cfg)
    check('a PowerOff that failed still drops the wanted input: it would turn the bar on again',
          [e for e in requests(events(2.5)) if e.startswith('POST')] == ['POST %s refused' % SWITCH])
    late = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 4000
    p.send('VolumeUp', id='8', ts=late, device_id='4', config=cfg)
    p.send('PowerOff', ts=late, device_id='4', config=cfg)
    ev = requests(events(3))
    check('a volume press that waited 4 s is dropped and the Hub told; PowerOff still runs',
          [e for e in ev if e.startswith('POST')] == ['POST %s value=false' % SWITCH]
          and {'id': '8', 'ok': False, 'reason': 'waited too long'} in reports(0.1))


def lost_packets():
    ready()
    events(3)                          # until the volume just read is too old to step from
    fake.send_signal(signal.SIGALRM)   # the bar takes the step, its answer is lost
    reports(0.1)
    p.send('VolumeDown', device_id='4', config=cfg)
    ev = requests(events(1.4))         # past the retransmit of other requests
    check('a relative step whose answer is lost is not sent twice', ev == ['POST %s volumeDown' % STEP])
    check('the state is read soon after a failed command', reported(lambda st: st[0].get('volume') == 0.09, 2.5))
    events(2.2)                        # until the volume just read is too old to step from
    fake.send_signal(signal.SIGALRM)
    p.send('VolumeUp', device_id='4', config=cfg)
    events(1.1)
    p.send('VolumeDown', device_id='4', config=cfg)
    ev = events(0.9)
    check('the next press opens a new session and steps',
          'established' in ev and requests(ev) == ['POST %s volumeDown' % STEP])

    fake.send_signal(signal.SIGUSR1)   # the bar forgets the session (a reboot)
    p.send('PowerOff', id='3', config=cfg)
    check('a lost session: the command is still done and answered within 2 s', reply('3') == {'id': '3', 'ok': True})
    ev = events(0.3)
    check('a lost session is reopened and the command still done',
          'established' in ev and requests(ev) == ['POST %s value=false' % SWITCH])

    fake.send_signal(signal.SIGUSR1)
    fake.send_signal(signal.SIGWINCH)  # and the first packet of the new handshake is lost
    p.send('PowerOn', id='11', config=cfg)
    check('a lost handshake packet is sent again within the 2 s', reply('11') == {'id': '11', 'ok': True}
          and 'lost a ClientHello' in events(0.3))

    fake.send_signal(signal.SIGUSR1)
    fake.send_signal(signal.SIGPROF)
    p.send('PowerOn', id='13', config=cfg)
    check('a refused handshake is started again at once: the command is done within the 2 s',
          reply('13') == {'id': '13', 'ok': True} and events(0.3).count('refused a handshake') == 2)

    fake.send_signal(signal.SIGUSR1)
    fake.send_signal(signal.SIGURG)    # the bar's last handshake packet is lost
    p.send('PowerOn', id='16', config=cfg)
    r16, ev = reply('16'), events(0.3)
    check('a repeated handshake flight has new record numbers: a bar with replay protection answers it',
          r16 == {'id': '16', 'ok': True} and 'lost our Finished' in ev and 'the client repeats its Finished' in ev
          and 'dropped a replayed record' not in ev and ev.count('established') == 1)

    events(0.1, most=0.5)
    fake.send_signal(signal.SIGXFSZ)   # one answer comes later than the plugin waits for it
    down = reported(lambda st: not st[0]['available'], 9)
    ev = events(0.1, most=0.5)
    check('a late answer to a state read is asked for again on the same session',
          not down and 'late' in ev and requests(ev[ev.index('late'):])[-1:] == ['GET %s' % AUDIO]
          and not any(e.startswith('handshake') or e == 'close_notify' for e in ev))

    events(0.1, most=0.5)
    fake.send_signal(signal.SIGUSR1)
    seen = wait_for(lambda: 'no session' in events(0.05, most=0.05), 8)   # a state read waits on the lost session
    p.send('PowerOn', id='14', config=cfg)
    check('a command that waited behind a read on a lost session gets a new one: done within the 2 s',
          seen and reply('14') == {'id': '14', 'ok': True})

    fake.send_signal(signal.SIGUSR1)
    ev = events(0.1, most=8)
    check('a session lost while idle is reopened without a key press',
          'established' in ev and 'GET %s' % AUDIO in ev)
    reports(0.1)
    fake.send_signal(signal.SIGHUP)    # the input is answered but not switched...
    p.send('InputHDMI1', device_id='4', config=cfg)
    events(0.3)
    fake.send_signal(signal.SIGSTOP)   # ...and then the bar is unplugged
    gone = reported([{'device': '4', 'available': False, 'power': 'unknown'}], 10)
    fake.send_signal(signal.SIGCONT)
    check('a bar lost while its input is checked is reported unavailable at once, not after 15 s', gone)
    check('and available again once it answers', reported(lambda st: st[0]['available']))


def outages_and_settings():
    ready()
    fake.send_signal(signal.SIGSTOP)   # the bar is unplugged
    gone = reported([{'device': '4', 'available': False, 'power': 'unknown'}], 17)
    fake.send_signal(signal.SIGCONT)
    check('a bar that does not answer is reported unavailable, its power unknown', gone)
    p.send('PowerOff', id='17', config=cfg)
    check('a command that gets through ends the outage: the state follows, not after the retry wait',
          reply('17') == {'id': '17', 'ok': True} and reported(lambda st: st[0]['available'], 2.8))
    fake.send_signal(signal.SIGSTOP)   # unplugged just after a state read: the next one is 5 s away
    time.sleep(5.3)
    p.send('PowerOff', id='12', config=cfg)
    r12 = reply('12')
    fake.send_signal(signal.SIGCONT)
    check('a command that waits behind a state read is refused within the 2 s too', r12 and r12['ok'] is False)
    events(1)

    reported(lambda st: st[0]['available'])   # the session is back
    fake.send_signal(signal.SIGSTOP)
    p.send('PowerToggle', id='4', config=cfg)
    r4 = reply('4')
    p.send('InputHDMI1', id='5', config=cfg)   # no session now
    r5 = reply('5')
    fake.send_signal(signal.SIGCONT)
    check('a bar that does not answer: refused within the 2 s the Hub waits', r4 and r4['ok'] is False and r4.get('reason'))
    check('and again without a session', r5 and r5['ok'] is False and r5.get('reason'))
    events(3)

    p.send('PowerOn', id='6', config=dict(cfg, psk='ffeeddccbbaa99887766554433221100'))
    ev = events(1.5)
    check('a wrong PSK: the bar refuses it, nothing applied',
          'bad record MAC in handshake' in ev and requests(ev) == [])
    r6 = reply('6')
    check('wrong PSK: the Hub is told', r6 and r6['ok'] is False and 'wrong PSK' in r6['reason'])
    check('wrong PSK: logged as such', wait_for(lambda: p.logged('wrong PSK')))
    p.send('PowerOn', config=dict(cfg, host='h' * 70))
    check('a host name too long for its buffer is refused, not cut',
          requests(events()) == [] and wait_for(lambda: p.logged('host name too long')))
    p.send('PowerOn', id='9', config=dict(cfg, psk=''))
    r9 = reply('9')
    check('no PSK: the Hub is told', r9 and r9['ok'] is False and 'set Identity' in r9['reason'])
    p.send('PowerOn', id='10', config=dict(cfg, host=''))
    check('no host: the Hub is told', reply('10') == {'id': '10', 'ok': False, 'reason': 'no host configured'})
    check('no PSK: refused before any traffic',
          requests(events()) == [] and wait_for(lambda: p.logged('set Identity')))

    p.send('PowerOn', config=cfg)
    ev = events(1.2)
    check('back to the right PSK: a new session, the command done',
          'established' in ev and requests(ev) == ['POST %s value=true' % SWITCH])

def device_list():
    global p
    ready()
    events(0.1, most=0.2)
    rc = p.stop()
    ev = events()
    check('stops on SIGTERM', rc == 0)
    check('sends close_notify when it stops', 'close_notify' in ev)

    HubApi.devices = [other, device('4')]
    p = Bar(BIN, short + '/w', 'samsung-soundbar', ENV)
    p.send('InputHDMI2', device_id='9', config=cfg)      # sets the bar for the checks; not in the list
    events(0.3)
    p.stop()
    events(0.3)
    reports(0.1)
    p = Bar(BIN, short + '/w', 'samsung-soundbar', ENV)
    on = {}

    def first(st):
        on.update(st[0])
        return len(st) == 1
    check('after a start the state is reported without a command, under the plugin\'s own input names',
          reported(first) and on['device'] == '4' and on['available'] and on['input'] == 'HDMI2')

    def named(inputs, want, what):
        HubApi.devices = [other, device('4', inputs)]
        check(what, reported([dict(on, input=want)]))
    named([{'name': 'Fire {TV} \\', 'command': 'InputHDMI1'}, {'name': 'Caf\u00e9 "2"', 'command': 'InputHDMI2'}],
          'Caf\u00e9 "2"', 'an input is reported by the name the Hub\'s list gives its command')
    named([{'name': 'HDMI 2'}], 'HDMI 2', 'or by its own name, spelled as the list does')
    named([{'name': 'Apple TV', 'command': 'InputHDMI1'}], None, 'an input the list does not have is null')

    p.send('PowerOff', config=cfg)
    reported(lambda st: st[0]['power'] == 'off')
    fake.send_signal(signal.SIGSTOP)   # the state reads fail while new input names make the plugin report
    seen, end = [], time.time() + 15
    while time.time() < end and not (seen and not seen[-1]['available']):
        HubApi.devices = [other, device('4', [{'name': 'N%d' % (time.time() * 2), 'command': 'InputHDMI2'}])]
        seen += [r['states'][0] for r in reports(0.3) if r.get('states')]
    fake.send_signal(signal.SIGCONT)
    check('a state read that fails does not change what is reported until the bar counts as gone',
          len(seen) > 4 and not seen[-1]['available'] and all(d['power'] == 'off' for d in seen[:-1]))
    HubApi.devices = [device('4')]
    p.send('PowerOn', config=cfg)
    check('the bar is back', reported([dict(on, power='on', input='HDMI2')]))
    on.update(power='on', input='HDMI2')

    HubApi.devices = [device('4'), device('5', host='127.0.0.2'), device('6', source=''), device('7', psk='')]
    check('each listed soundbar is in every report, one without a stateSource is not; one without a key is unavailable',
          reported([on, {'device': '5', 'available': False, 'power': 'unknown'},
                    {'device': '7', 'available': False, 'power': 'unknown'}]))
    HubApi.devices = [device('5', host='127.0.0.2')]
    check('a device removed from the Hub is reported no more', reported(lambda st: [d['device'] for d in st] == ['5'])
          and not reported(lambda st: any(d['device'] == '4' for d in st), 3))
    check('its session is closed', 'close_notify' in events(0.1, most=1))
    HubApi.devices = [device('4')]
    check('and again once it is back', reported([on]))

    def name(host, ip):
        with open(os.path.join(short, host), 'w') as f:
            f.write(ip)
    name('bar', '127.0.0.2')
    HubApi.devices = [device('4', host='bar')]
    check('a host name is looked up', reported([{'device': '4', 'available': False, 'power': 'unknown'}]))
    name('bar', '127.0.0.1')
    check('and again when the bar does not answer: it may have a new address', reported([on]))
    events(0.1, most=0.2)
    fake.send_signal(signal.SIGXCPU)   # like a model without the audio resource
    gaps, closed, end = [], None, time.time() + 12
    while time.time() < end and len(gaps) < 2:
        for e in events(0.02, most=0.02):
            if e == 'close_notify':
                closed = time.time()
            elif closed and e.startswith('handshake'):
                gaps.append(time.time() - closed)
                closed = None
    check('after failed reads on an open session the next one is opened at once', len(gaps) == 2 and max(gaps) < 0.3)
    check('a bar that lacks one of the resources is reported unavailable',
          reported([{'device': '4', 'available': False, 'power': 'unknown'}], 15))
    fake.send_signal(signal.SIGXCPU)
    reported([on])

def lookups_and_ports():
    global fake
    HubApi.devices = [device('4'), device('5', host='slow')]
    reported(lambda st: len(st) == 2)
    late = []
    for i in range(8):
        p.send('MuteOff', id='m%d' % i, config=cfg)
        late += [] if reply('m%d' % i, 1.5) else [i]
        time.sleep(0.3)
    check('a name server that does not answer for one bar does not hold up another', not late)

    HubApi.devices = [device('4', host='lag')]
    reported(lambda st: len(st) == 1 and st[0]['available'])
    fake.kill()
    fake.wait()
    reported(lambda st: not st[0]['available'], 20)
    events(0.2)
    fake = start_fake(PORT, ())        # does not say its secure port
    check('a slow lookup and no answer about the port leave time for the handshake',
          reported(lambda st: st[0]['available'], 12))
    fake.kill()
    fake.wait()
    events(0.2)
    fake = start_fake(PORT)

    HubApi.devices = [device('4')]
    reported(lambda st: len(st) == 1 and st[0]['available'])
    fake.kill()                        # the bar restarts, and has another secure port then
    fake.wait()
    events(0.2)
    fake = start_fake(PORT + 1)
    ev = events(0.1, most=12)
    check('a bar that restarted on another port is found again without a key press',
          'established' in ev and wait_for(lambda: p.logged('secure port is now %d (was %d)' % (PORT + 1, PORT))))
    reports(0.1)
    p.send('MuteOff', id='15', config=cfg)
    check('a command with the old port in its settings uses the new one, on the same session',
          reply('15') == {'id': '15', 'ok': True} and not any(e.startswith('handshake') for e in events(2)))
    HubApi.devices = [device('4', psk='ffeeddccbbaa99887766554433221100')]
    check('new settings in the list are used at once', reported([{'device': '4', 'available': False, 'power': 'unknown'}]))


try:
    [commands, lost_packets, outages_and_settings, device_list, lookups_and_ports][PART - 1]()
    with open(p.log_path) as f:
        log = f.read().lower()
    check('the identity and PSK never appear in the log',
          PSK not in log and IDENTITY not in log and IDENTITY.replace('-', '') not in log)
finally:
    p.stop()
    fake.kill()
    shutil.rmtree(short)
print('samsung-soundbar fake soundbar, part %d: %s' % (PART, 'all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
