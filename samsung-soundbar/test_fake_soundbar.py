#!/usr/bin/env python3
"""samsung-soundbar against fake_soundbar (DTLS-PSK CoAP on 127.0.0.1:25879). The plugin is built
with -DSB_IDLE_MS=3000 -DSB_RETRY_MS=1000 -DSB_RPC_MS=800; fake_soundbar.c is built next to it.
Usage: test_fake_soundbar.py <plugin bin> <work>"""
import os, queue, shutil, signal, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
FAKE = os.path.join(os.path.dirname(os.path.abspath(BIN)), 'fake_soundbar')
PORT = 25879
SB_VOL_CACHE_S = 2.1   # soundbar.h SB_VOL_CACHE_MS, and a little
IDENTITY = '01234567-89ab-cdef-0123-456789abcdef'
PSK = '00112233445566778899aabbccddeeff'
AUDIO, SWITCH = '/sec/networkaudio/audio', '/sec/networkaudio/switch/binary'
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
p = Plugin(BIN, short + '/w', 'samsung-soundbar')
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

    time.sleep(SB_VOL_CACHE_S)
    p.send('VolumeDown', config=cfg)
    check('one VolumeDown with no cached volume: one relative step, no read',
          requests(events()) == ['POST %s volumeDown' % STEP])
    p.send('Mute', config=cfg)
    check('Mute toggles: reads mute=false, writes mute=true',
          requests(events()) == ['GET %s' % AUDIO, 'POST %s mute=true' % AUDIO])
    p.send('MuteOff', config=cfg)
    check('MuteOff -> mute=false', requests(events()) == ['POST %s mute=false' % AUDIO])
    for cmd, want in (('InputHDMI2', 'mode=hdmi2'), ('InputBluetooth', 'mode=bt'),
                      ('SoundGame', 'soundmode=game'), ('SoundAdaptive', 'soundmode=adaptive sound')):
        p.send(cmd, config=cfg)
        got = requests(events())
        check('%s -> %s' % (cmd, want), len(got) == 1 and got[0].endswith(want))
    p.send('Reboot', config=cfg)
    check('unknown command: nothing sent, logged',
          requests(events()) == [] and wait_for(lambda: p.logged("unknown command 'Reboot'")))

    ev = events(0.1, most=5)
    check('a quiet session is checked with a read', 'GET %s' % AUDIO in ev and
          set(requests(ev)) == {'GET %s' % AUDIO} and not any(e.startswith('handshake') for e in ev))

    fake.send_signal(signal.SIGUSR1)   # the bar forgets the session (a reboot)
    p.send('PowerOff', config=cfg)
    ev = events(1.5)
    check('a lost session is reopened and the command still done',
          'established' in ev and requests(ev) == ['POST %s value=false' % SWITCH])

    fake.send_signal(signal.SIGUSR1)
    ev = events(0.1, most=6)
    check('a session lost while idle is reopened without a key press',
          'established' in ev and 'GET %s' % AUDIO in ev)

    p.send('PowerOn', config=dict(cfg, psk='ffeeddccbbaa99887766554433221100'))
    ev = events(1.5)
    check('a wrong PSK: the bar refuses it, nothing applied',
          'bad record MAC in handshake' in ev and requests(ev) == [])
    check('wrong PSK: logged as such', wait_for(lambda: p.logged('wrong PSK')))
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
