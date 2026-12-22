#!/usr/bin/env python3
"""End-to-end check of the mantelmount-udp plugin against a fake MantelMount (UDP on 127.0.0.1).

  gcc -I <common> mantelmount_udp.c -o <bin> && python3 test_fake_mount.py <bin> <work dir>
"""
import os, socket, subprocess, sys, threading, time, json, queue

BIN, WORK = sys.argv[1], sys.argv[2]
os.makedirs(WORK, exist_ok=True)
SOCK = os.path.join(WORK, 'mount.sock')
os.environ['HARMONY_PLUGIN_DATA'] = os.path.join(WORK, 'data')
STATUS = '/tmp/plugins/mantelmount-udp.status'

got = queue.Queue()
answer = {'on': True}
srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
srv.bind(('127.0.0.1', 0))
PORT = srv.getsockname()[1]


def serve():
    while True:
        data, addr = srv.recvfrom(256)
        line = data.decode().rstrip('\r\n')
        got.put((line, data.endswith(b'\r')))
        if line == 'MMQ' and answer['on']:
            srv.sendto(b'MMR0\r', addr)  # a spurious reply first: the plugin must skip it
            srv.sendto(b'MMQ0,117,0,-6878,-6873,1,21,0,0,563,0,1,1,1,x,y\r', addr)


threading.Thread(target=serve, daemon=True).start()
log = open(os.path.join(WORK, 'plugin.log'), 'w')
proc = subprocess.Popen([BIN, SOCK], stdout=log, stderr=subprocess.STDOUT)
for _ in range(50):
    if os.path.exists(SOCK):
        break
    time.sleep(0.05)
out = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


def send(command, action='tap', ts=None, host='127.0.0.1'):
    msg = {'plugin_id': 'mantelmount-udp', 'command': command, 'action': action, 'value': 0,
           'ts': mono_ms() if ts is None else ts, 'config': {'host': host, 'port': PORT}}
    out.sendto(json.dumps(msg, separators=(',', ':')).encode(), SOCK)


last_jog = [None]


def next_packet(timeout):
    # the plugin resends a running jog every 150 ms (the mount jogs only while it keeps arriving):
    # a packet equal to the jog in progress is that resend, not a new command
    end = time.time() + timeout
    while True:
        line, cr = got.get(timeout=max(0.001, end - time.time()))
        if line == 'MMJ0' or not line.startswith('MMJ'):
            last_jog[0] = None
        elif line == last_jog[0]:
            continue
        else:
            last_jog[0] = line
        return line, cr


def expect(*lines, wait=1.0):
    seen = []
    for _ in lines:
        line, cr = next_packet(wait)
        assert cr, f'{line} was sent without the CR'
        seen.append(line)
    assert seen == list(lines), f'got {seen}, want {list(lines)}'


def expect_none(wait=0.3):
    try:
        p = next_packet(wait)
    except queue.Empty:
        return
    raise AssertionError(f'unexpected {p}')


def status():
    for _ in range(30):
        if os.path.exists(STATUS):
            try:
                return json.load(open(STATUS))
            except ValueError:
                pass
        time.sleep(0.1)
    raise AssertionError('no status file')


try:
    # one-shot commands
    for cmd, wire in [('Home', 'MMR0'), ('M1', 'MMR1'), ('M9', 'MMR9'), ('Stop', 'MMJ0'),
                      ('SaveM3', 'MMS3'), ('MMR4', 'MMR4')]:
        send(cmd)
        expect(wire)
    # blocked commands
    for cmd in ['M0', 'MMQ', 'MMS0', 'MMJ9', 'SaveM0', 'Bogus', 'MMR10']:
        send(cmd)
        expect_none(0.15)
    send('Home', 'release')
    expect_none(0.15)
    send('Home', host='localhost')
    expect('MMR0')
    send('Home', host='bad/name')
    expect_none()
    send('Home', host='')
    expect_none(0.15)
    # a stale repeat is dropped
    send('M2', 'repeat', ts=mono_ms() - 5000)
    expect_none(0.15)

    # jog: press starts, repeats keep it alive, release stops
    send('JogUp', 'press')
    expect('MMJ2')
    for _ in range(3):
        time.sleep(0.2)
        send('JogUp', 'repeat')
    expect_none(0.05)
    send('JogUp', 'release')
    expect('MMJ0')
    # a held jog is sent again every ~150 ms: the mount jogs only while commands keep arriving
    send('JogRight', 'press')
    time.sleep(0.15)
    for _ in range(3):
        send('JogRight', 'repeat')
        time.sleep(0.15)
    send('JogRight', 'release')
    time.sleep(0.2)
    raw = []
    while not got.empty():
        raw.append(got.get()[0])
    assert raw[0] == 'MMJ1' and raw[-1] == 'MMJ0' and raw.count('MMJ1') >= 3, raw
    last_jog[0] = None
    # a lost release: the hold deadline stops the motor
    send('JogLeft', 'press')
    expect('MMJ3')
    expect('MMJ0', wait=2.0)
    expect_none()

    # a Hub button that sends the same jog as a tap on every repeat, 700 ms apart (longer than the
    # hold deadline): the first gap stops and restarts it once, then the deadline follows the gap
    send('JogDown', 'tap')
    expect('MMJ4')
    expect('MMJ0', wait=1.0)
    time.sleep(0.1)
    send('JogDown', 'tap')
    expect('MMJ4')
    for _ in range(3):
        time.sleep(0.7)
        send('JogDown', 'tap')
        expect_none(0.1)
    expect('MMJ0', wait=2.5)
    expect_none()

    # an empty datagram does not kill the daemon
    out.sendto(b'', SOCK)
    time.sleep(0.1)
    assert proc.poll() is None

    # pairing check
    if os.path.exists(STATUS):
        os.unlink(STATUS)
    send('', 'start_pair')
    st = status()
    assert st['ok'] and 'firmware 563' in st['message'], st
    expect('MMQ')
    os.unlink(STATUS)
    answer['on'] = False
    send('', 'start_pair')
    st = status()
    assert not st['ok'] and 'No answer' in st['message'], st
    os.unlink(STATUS)
    send('', 'start_pair', host='')
    st = status()
    assert not st['ok'] and 'IP address' in st['message'], st
    print('ALL OK')
finally:
    proc.terminate()
    proc.wait(timeout=5)
    if os.path.exists(STATUS):
        os.unlink(STATUS)
