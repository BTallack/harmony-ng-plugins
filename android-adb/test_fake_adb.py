#!/usr/bin/env python3
"""android-adb against a fake ADB device that checks the packets, runs no command, and can refuse,
hang, flood or drop. Each listening port is a device whose "hid" tool works, is missing, refuses the
stream or never shows the remote in "dumpsys input". Built with REPLY_MS=1000, RUN_MS=3000,
PAIR_MS=4000, HID_RETRY_MS=2000."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import threading
import time

binary, work = sys.argv[1], Path(sys.argv[2])
work.mkdir(parents=True, exist_ok=True)
sock = str(work / 'adb.sock')
status = Path('/tmp/plugins/android-adb.status')
CNXN, AUTH, OPEN, OKAY, CLSE, WRTE = 0x4E584E43, 0x48545541, 0x4E45504F, 0x59414B4F, 0x45534C43, 0x45545257
TOKEN, SIGNATURE, PUBKEY = 1, 2, 3
MARK = '\necho HNG_EXIT=$?'

ran, auths, conns = [], [], []
hid_log, keys = [], []  # the virtual remote: its stream and checks; usages reported (0: all up)
hid_now = {}            # the open remote stream: c, local, remote
names_seen = set()      # every registered name: each registration takes a new one
trusted = False   # the user chose Always allow
accept = True     # what the user answers


def exactly(c, n):
    buf = b''
    while len(buf) < n:
        chunk = c.recv(n - len(buf))
        if not chunk:
            raise EOFError
        buf += chunk
    return buf


def send(c, cmd, a0, a1, data=b''):
    c.sendall(struct.pack('<6I', cmd, a0, a1, len(data), sum(data) & 0xFFFFFFFF, cmd ^ 0xFFFFFFFF) + data)


def recv(c):
    cmd, a0, a1, n, crc, magic = struct.unpack('<6I', exactly(c, 24))
    data = exactly(c, n)
    assert magic == cmd ^ 0xFFFFFFFF and crc == sum(data) & 0xFFFFFFFF
    return cmd, a0, a1, data


def hid_write(c, local, remote, data, registered):
    for line in data.decode().splitlines():
        obj = json.loads(line)
        assert obj['id'] == 1
        if obj['command'] == 'register':
            assert obj['name'].startswith('Harmony-NG Remote ') and obj['descriptor'][:2] == [5, 12]
            assert obj['name'] not in names_seen, 'a name of its own per registration'
            names_seen.add(obj['name'])
            registered[local] = obj['name']
            hid_log.append('register')
        else:
            assert obj['command'] == 'report' and local in registered and len(obj['report']) == 2
            keys.append(obj['report'][0] | obj['report'][1] << 8)
    send(c, OKAY, remote, local)


def device(c, mode):
    global trusted
    streams, registered = {}, {}  # the remote's streams on this connection, and their names
    try:
        cmd, _, maxdata, _ = recv(c)
        assert cmd == CNXN
        send(c, AUTH, TOKEN, 0, b'\1' * 20)
        cmd, kind, _, data = recv(c)
        assert cmd == AUTH and kind == SIGNATURE and len(data) == 256
        auths.append('signature')
        if not trusted:
            send(c, AUTH, TOKEN, 0, b'\2' * 20)
            cmd, kind, _, data = recv(c)
            assert cmd == AUTH and kind == PUBKEY and data.endswith(b' harmony-ng@hub\0')
            auths.append('pubkey')
            if not accept:
                time.sleep(10)
                return
            time.sleep(1.5)  # longer than REPLY_MS: the user looks for the remote
            trusted = True
        send(c, CNXN, 0x01000000, 262144, b'device::\0')
        while True:
            cmd, local, _, data = recv(c)
            if cmd == WRTE and local in streams:
                hid_write(c, local, streams[local], data, registered)
                continue
            if cmd == CLSE and local in streams:
                hid_log.append('closed')
                del streams[local]
                registered.pop(local, None)
                continue
            if cmd != OPEN:
                continue
            svc = data.rstrip(b'\0').decode()
            remote = 100 + local
            check = 'dumpsys input' in svc
            if svc == 'shell:hid -':
                hid_log.append('open')
                if mode == 'refuse':
                    send(c, CLSE, 0, local)
                    continue
                send(c, OKAY, remote, local)
                if mode == 'missing':
                    send(c, WRTE, remote, local, b'/system/bin/sh: hid: not found\n')
                    send(c, CLSE, remote, local)
                    continue
                streams[local] = remote
                hid_now.update(c=c, local=local, remote=remote, streams=streams, registered=registered)
                continue
            if check:
                hid_log.append('listed?')
            else:
                ran.append(svc.replace(MARK, ''))
            if 'refuse' in svc:
                send(c, CLSE, 0, local)
                continue
            if 'dead' in svc:
                continue
            send(c, OKAY, remote, local)
            if svc == 'reboot:':
                return
            assert svc.startswith('shell:') and svc.endswith(MARK)
            if 'hang' in svc:
                continue
            if 'slow' in svc:
                time.sleep(2)
            out = b'x' * 20000 if 'big' in svc else b'ok\r\n'
            # the check must look for the name of a remote registered on this connection
            listed = mode == 'ok' and any("'%s'" % n in svc for n in registered.values())
            out += b'HNG_EXIT=%d\r\n' % (253 if 'missing' in svc else 1 if check and not listed else 0)
            while out:
                # a packet over the agreed size too: it must not break the connection
                n = len(out) if 'huge' in svc else maxdata - 5
                send(c, WRTE, remote, local, out[:n])
                out = out[n:]
                assert recv(c)[:3] == (OKAY, local, remote)
            send(c, CLSE, remote, local)
            assert recv(c)[0] == CLSE
    except (EOFError, OSError):
        pass
    finally:
        c.close()


def accept_loop(srv, mode):
    while True:
        try:
            c = srv.accept()[0]
        except OSError:
            return
        conns.append(c)
        threading.Thread(target=device, args=(c, mode), daemon=True).start()


def listen(mode):
    srv = socket.create_server(('127.0.0.1', 0))
    threading.Thread(target=accept_loop, args=(srv, mode), daemon=True).start()
    return srv, srv.getsockname()[1]


srv, port = listen('missing')  # most of the commands below go through input keyevent
ports = {mode: listen(mode)[1] for mode in ('ok', 'refuse', 'unlisted')}
tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(str(work / 'hub.sock'))
hub.settimeout(20)
log = (work / 'plugin.log').open('w')
proc = subprocess.Popen([binary, sock], stdout=log, stderr=subprocess.STDOUT,
                        env=dict(os.environ, HARMONY_PLUGIN_DATA=str(work), HARMONY_HUB_SOCKET=str(work / 'hub.sock')))


def tell(command, action='tap', at=None, **kw):
    msg = dict(command=command, action=action, config={'host': '127.0.0.1', 'port': at or port}, **kw)
    tx.sendto(json.dumps(msg).encode(), sock)


def ask(command, action='tap', at=None, **kw):
    tell(command, action, at, id='7', **kw)
    reply = json.loads(hub.recv(4096))
    assert reply['id'] == '7'
    return reply


def runs(command, *expected, ok=True, reason='', action='tap', at=None):
    """command gives exactly these services on the device, each once"""
    ran.clear()
    reply = ask(command, action, at)
    assert reply['ok'] == ok and reason in reply.get('reason', ''), (command, reply)
    assert ran == list(expected), (command, ran)


def pair(stage):
    status.unlink(missing_ok=True)
    tell('pair', 'start_pair')
    stages = []
    end = time.time() + 15
    while time.time() < end:
        if status.exists():
            st = json.loads(status.read_text())
            if not stages or stages[-1] != st['stage']:
                stages.append(st['stage'])
            if st['stage'] in ('done', 'error'):
                break
        time.sleep(.02)
    assert stages == ['confirm_on_device', stage], stages


try:
    for _ in range(1500):  # the RSA key is made after the socket is bound
        if os.path.exists(work / 'adbkey'):
            break
        time.sleep(.02)
    assert os.stat(work / 'adbkey').st_mode & 0o777 == 0o600

    # a button press never asks the user to allow the Hub
    runs('Home', ok=False, reason='not paired')
    assert auths == ['signature']
    accept = False
    pair('error')
    accept = True
    auths.clear()
    pair('done')
    assert auths == ['signature', 'pubkey']

    n = len(conns)
    # no hid tool: the remote is tried once, and the key goes through input keyevent
    runs('Home', 'shell:input keyevent 3')
    assert hid_log == ['open'] and not keys, hid_log
    hid_log.clear()
    runs('Home', 'shell:input keyevent 3')
    assert not hid_log, 'tried again later only'
    runs('Home', 'shell:input keyevent 3')
    runs('Home', 'shell:input keyevent 3', action='press')  # a short press is no long press
    runs('longpress:Home', 'shell:input keyevent --longpress 3')
    ran.clear()
    for action in ('press', 'repeat', 'release'):
        tell('Up', action)
        tell('Select', action)
    tell('Up', 'repeat', ts=1)  # waited too long
    assert ask('Down')['ok']
    assert ran == ['shell:input keyevent %d' % k for k in (19, 23, 19, 20)], ran

    runs('text:it\'s a "b"', 'shell:input text \'it\'\\\'\'s%sa%s"b"\'')
    runs('app:com.netflix.ninja', "shell:monkey -p 'com.netflix.ninja' -c android.intent.category.LEANBACK_LAUNCHER"
                                  ' -c android.intent.category.LAUNCHER 1')
    runs('app:https://youtube.com', "shell:am start -a android.intent.action.VIEW -d 'https://youtube.com'")
    runs('app:missing', "shell:monkey -p 'missing' -c android.intent.category.LEANBACK_LAUNCHER"
                                ' -c android.intent.category.LAUNCHER 1', ok=False, reason='failed on the device')
    runs('shell:refuse', 'shell:refuse', ok=False, reason='refused')
    runs('shell:big', 'shell:big')
    runs('shell:big huge', 'shell:big huge')
    runs('shell:slow', 'shell:slow')  # longer than REPLY_MS
    runs('nonsense', ok=False, reason='unknown command')
    assert len(conns) == n, 'one connection for all of it'

    # each of these goes out once, and the plugin answers in time
    t = time.time()
    runs('shell:hang', 'shell:hang', ok=False, reason='still running')
    runs('shell:dead', 'shell:dead', ok=False, reason='no answer')
    assert time.time() - t < 6
    runs('Reboot', 'reboot:')
    runs('Home', 'shell:input keyevent 3')

    # a connection the device closed is replaced before the next command
    conns[-1].shutdown(socket.SHUT_RDWR)
    time.sleep(.2)
    runs('Home', 'shell:input keyevent 3')

    def keys_are(*expected, wait=2.0):
        end = time.time() + wait
        while time.time() < end and len(keys) < len(expected):
            time.sleep(.02)
        time.sleep(.1)  # and nothing more
        assert keys == list(expected), [hex(k) for k in keys]
        keys.clear()

    # the virtual remote: registered once, listed, then each key is a report
    ok = ports['ok']
    hid_log.clear()
    runs('Home', at=ok)
    assert hid_log == ['open', 'register', 'listed?'], hid_log
    keys_are(0x223, 0)
    runs('Select', at=ok)
    runs('VolumeUp', at=ok)
    keys_are(0x41, 0, 0xE9, 0)
    runs('Pause', 'shell:input keyevent 127', at=ok)  # Consumer Pause is KEY_PAUSE: BREAK on Android
    runs('longpress:Home', 'shell:input keyevent --longpress 3', at=ok)
    runs('5', 'shell:input keyevent 12', at=ok)
    runs('text:hi', "shell:input text 'hi'", at=ok)
    assert hid_log == ['open', 'register', 'listed?'] and not keys, 'registered once'

    # held: down until the release; the Hub's repeats keep it down, the device repeats it
    tell('Up', 'press', at=ok)
    for _ in range(4):
        time.sleep(.3)
        tell('Up', 'repeat', at=ok)
    time.sleep(.3)
    assert keys == [0x42], keys
    tell('Up', 'release', at=ok)
    keys_are(0x42, 0)
    # a held key with no release is let go at the hold deadline
    tell('Home', 'press', at=ok)
    keys_are(0x223, wait=.4)
    keys_are(0, wait=1.5)
    # the next key while one is held: the single-slot report lets go of the first
    tell('Down', 'press', at=ok)
    assert ask('Left', at=ok)['ok']
    tell('Down', 'release', at=ok)  # no longer down: nothing to send
    keys_are(0x43, 0x44, 0)
    # a non-repeating key that is not held drops its repeats, as before
    ran.clear()
    tell('Back', 'repeat', at=ok)
    tell('Back', 'release', at=ok)
    assert ask('Menu', at=ok)['ok'] and not ran
    keys_are(0x40, 0)

    # the remote ended on the device: the next key registers it again
    hid_log.clear()
    del hid_now['streams'][hid_now['local']]  # the plugin's CLSE in answer is not the plugin closing it
    hid_now['registered'].pop(hid_now['local'], None)
    send(hid_now['c'], CLSE, hid_now['remote'], hid_now['local'])
    time.sleep(.2)
    runs('Back', at=ok)
    assert hid_log == ['open', 'register', 'listed?'], hid_log
    keys_are(0x224, 0)

    # the remote refused, or never listed: input keyevent, and the remote again after HID_RETRY_MS
    for mode, tried in (('refuse', ['open']), ('unlisted', ['open', 'register', 'listed?', 'closed'])):
        hid_log.clear()
        runs('Home', 'shell:input keyevent 3', at=ports[mode])
        time.sleep(.1)
        assert hid_log == tried, (mode, hid_log)
        hid_log.clear()
        runs('Home', 'shell:input keyevent 3', at=ports[mode])
        assert not hid_log, mode
    time.sleep(2.1)
    runs('Home', 'shell:input keyevent 3', at=ports['refuse'])
    assert hid_log == ['open'], hid_log
    assert not keys

    commands = json.loads(Path(__file__).with_name('manifest.json').read_text())['device_definition']['default_commands']
    for cmd in commands:
        assert cmd['keyCode'].startswith('PLUGIN:android-adb:')
        name = cmd['keyCode'].split(':')[2]
        assert ask(name)['ok'] or name == 'WakeOnLan', cmd

    # off: no Wake-on-LAN address is known for the fake
    srv.shutdown(socket.SHUT_RDWR)
    srv.close()  # the last command, Reboot, closed the connection
    assert commands[-1]['name'] == 'Reboot' and 'MAC' in ask('PowerOn')['reason']

    proc.terminate()
    assert proc.wait(timeout=3) == 0
    print('android-adb pairing, keys, virtual remote, launch, refusals, hangs and reconnects passed')
finally:
    proc.kill()
    proc.wait()
    log.close()
    tx.close()
    hub.close()
    status.unlink(missing_ok=True)
