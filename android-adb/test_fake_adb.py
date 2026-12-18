#!/usr/bin/env python3
"""android-adb against a fake ADB device that checks the packets, runs no command, and can refuse,
hang, flood or drop. Built with REPLY_MS=1000, RUN_MS=3000, PAIR_MS=4000."""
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


def device(c):
    global trusted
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
            if cmd != OPEN:
                continue
            svc = data.rstrip(b'\0').decode()
            ran.append(svc.replace(MARK, ''))
            remote = 100 + local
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
            out += b'HNG_EXIT=%d\r\n' % (253 if 'missing' in svc else 0)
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


def accept_loop():
    while True:
        try:
            c = srv.accept()[0]
        except OSError:
            return
        conns.append(c)
        threading.Thread(target=device, args=(c,), daemon=True).start()


srv = socket.create_server(('127.0.0.1', 0))
port = srv.getsockname()[1]
threading.Thread(target=accept_loop, daemon=True).start()
tx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(str(work / 'hub.sock'))
hub.settimeout(20)
log = (work / 'plugin.log').open('w')
proc = subprocess.Popen([binary, sock], stdout=log, stderr=subprocess.STDOUT,
                        env=dict(os.environ, HARMONY_PLUGIN_DATA=str(work), HARMONY_HUB_SOCKET=str(work / 'hub.sock')))


def tell(command, action='tap', **kw):
    msg = dict(command=command, action=action, config={'host': '127.0.0.1', 'port': port}, **kw)
    tx.sendto(json.dumps(msg).encode(), sock)


def ask(command, action='tap', **kw):
    tell(command, action, id='7', **kw)
    reply = json.loads(hub.recv(4096))
    assert reply['id'] == '7'
    return reply


def runs(command, *expected, ok=True, reason='', action='tap'):
    """command gives exactly these services on the device, each once"""
    ran.clear()
    reply = ask(command, action)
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
    print('android-adb pairing, keys, launch, refusals, hangs and reconnects passed')
finally:
    proc.kill()
    proc.wait()
    log.close()
    tx.close()
    hub.close()
    status.unlink(missing_ok=True)
