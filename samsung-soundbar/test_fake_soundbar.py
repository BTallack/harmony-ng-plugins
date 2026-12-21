#!/usr/bin/env python3
"""samsung-soundbar against fake_soundbar (DTLS-PSK CoAP on 127.0.0.1:25879). The plugin is built
with -DSB_IDLE_MS=5000 -DSB_RETRY_MS=1000 -DSB_RPC_MS=1500; fake_soundbar.c is built next to it.
Usage: test_fake_soundbar.py <plugin bin> <work>"""
import json, os, queue, shutil, signal, socket, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
FAKE = os.path.join(os.path.dirname(os.path.abspath(BIN)), 'fake_soundbar')
PORT = 25879
IDENTITY = '01234567-89ab-cdef-0123-456789abcdef'
PSK = '00112233445566778899aabbccddeeff'
AUDIO, SWITCH = '/sec/networkaudio/audio', '/sec/networkaudio/switch/binary'
MODE = '/sec/networkaudio/mode'
STATE = ['GET %s' % x for x in (SWITCH, MODE, AUDIO)]   # one read of the bar's state
STEP = '/sec/networkaudio/volumeUpDown'

fake = subprocess.Popen([FAKE, str(PORT), PSK], stdout=subprocess.PIPE, text=True)
lines = queue.Queue()
threading.Thread(target=lambda: [lines.put(l.strip()) for l in fake.stdout], daemon=True).start()
assert lines.get(timeout=5) == 'listening'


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


p = Plugin(BIN, short + '/w', 'samsung-soundbar', {'HARMONY_HUB_SOCKET': short + '/w/hub.sock'})
cfg = {'host': '127.0.0.1', 'port': PORT, 'identity': IDENTITY, 'psk': PSK}

try:
    p.send('PowerOn', config=cfg)
    ev = events()
    check('first command opens a session from the fixed source port 60001',
          'handshake from port 60001' in ev and 'established' in ev)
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
    p.send('Reboot', config=cfg)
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
    late = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000) - 4000
    p.send('VolumeUp', id='8', ts=late, device_id='4', config=cfg)
    p.send('PowerOff', ts=late, device_id='4', config=cfg)
    ev = requests(events(3))
    check('a volume press that waited 4 s is dropped and the Hub told; PowerOff still runs',
          [e for e in ev if e.startswith('POST')] == ['POST %s value=false' % SWITCH]
          and {'id': '8', 'ok': False, 'reason': 'waited too long'} in reports(0.1))

    fake.send_signal(signal.SIGALRM)   # the bar takes the step, its answer is lost
    p.send('VolumeDown', device_id='4', config=cfg)
    ev = requests(events(1.4))         # past the 1 s retransmit of other requests
    check('a relative step whose answer is lost is not sent twice', ev == ['POST %s volumeDown' % STEP])
    p.send('VolumeDown', device_id='4', config=cfg)
    ev = events(0.9)
    check('the next press opens a new session and steps',
          'established' in ev and requests(ev) == ['POST %s volumeDown' % STEP])

    fake.send_signal(signal.SIGUSR1)   # the bar forgets the session (a reboot)
    p.send('PowerOff', config=cfg)
    ev = events(1.9)
    check('a lost session is reopened and the command still done',
          'established' in ev and requests(ev) == ['POST %s value=false' % SWITCH])

    fake.send_signal(signal.SIGUSR1)
    ev = events(0.1, most=8)
    check('a session lost while idle is reopened without a key press',
          'established' in ev and 'GET %s' % AUDIO in ev)
    reports(0.1)
    fake.send_signal(signal.SIGHUP)    # the input is answered but not switched...
    p.send('InputHDMI1', device_id='4', config=cfg)
    events(0.3)
    fake.send_signal(signal.SIGSTOP)   # ...and then the bar is unplugged
    rep = reports(8)
    fake.send_signal(signal.SIGCONT)
    check('a bar lost while its input is checked is reported unavailable at once, not after 15 s',
          {'device': '4', 'available': False, 'power': 'unknown'} in [s for r in rep for s in r['states']])
    events(3)

    reports(0.1)
    fake.send_signal(signal.SIGSTOP)   # the bar is unplugged
    rep = reports(13)
    fake.send_signal(signal.SIGCONT)
    check('a bar that does not answer is reported unavailable, its power unknown', rep and
          rep[-1]['states'] == [{'device': '4', 'available': False, 'power': 'unknown'}])
    events(3)

    p.send('PowerOn', config=dict(cfg, psk='ffeeddccbbaa99887766554433221100'))
    ev = events(1.5)
    check('a wrong PSK: the bar refuses it, nothing applied',
          'bad record MAC in handshake' in ev and requests(ev) == [])
    check('wrong PSK: logged as such', wait_for(lambda: p.logged('wrong PSK')))
    p.send('PowerOn', config=dict(cfg, host='h' * 70))
    check('a host name too long for its buffer is refused, not cut',
          requests(events()) == [] and wait_for(lambda: p.logged('host name too long')))
    p.send('PowerOn', config=dict(cfg, psk=''))
    check('no PSK: refused before any traffic',
          requests(events()) == [] and wait_for(lambda: p.logged('set Identity')))

    p.send('PowerOn', config=cfg)
    ev = events(1.5)
    check('back to the right PSK: a new session, the command done',
          'established' in ev and requests(ev) == ['POST %s value=true' % SWITCH])
    with open(p.log_path) as f:
        log = f.read().lower()
    check('the identity and PSK never appear in the log',
          PSK not in log and IDENTITY not in log and IDENTITY.replace('-', '') not in log)
finally:
    rc = p.stop()
    ev = events()
    fake.kill()
    shutil.rmtree(short)
check('stops on SIGTERM', rc == 0)
check('sends close_notify when it stops', 'close_notify' in ev)
print('samsung-soundbar fake soundbar: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
