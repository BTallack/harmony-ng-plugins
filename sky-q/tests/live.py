#!/usr/bin/env python3
"""Test against a real Sky Q box: starts the plugin, sends commands as the Hub does, prints the
replies, state datagrams and plugin log. Usage: live.py <plugin binary> <box ip> <command>...
A command may be written command:action (e.g. Right:press Right:repeat Right:release)."""
import json, os, socket, subprocess, sys, tempfile, time

BIN, HOST, CMDS = sys.argv[1], sys.argv[2], sys.argv[3:]
work = tempfile.mkdtemp(prefix='skyq_live_')
hub_path, sock = os.path.join(work, 'hub.sock'), os.path.join(work, 'sky-q.sock')
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)
hub.settimeout(0.2)
log = os.path.join(work, 'plugin.log')
proc = subprocess.Popen([BIN, sock], stdout=open(log, 'w'), stderr=subprocess.STDOUT,
                        env=dict(os.environ, HARMONY_HUB_SOCKET=hub_path, HARMONY_PLUGIN_DATA=work))
for _ in range(100):
    if os.path.exists(sock):
        break
    time.sleep(0.05)


def drain(seconds):
    end = time.time() + seconds
    while time.time() < end:
        try:
            m = json.loads(hub.recv(4096))
        except socket.timeout:
            continue
        if 'states' in m:
            print('   state: ' + ', '.join('%s %s' % (s['device'], s['power']) for s in m['states']))
        else:
            print('   reply: ok=%s %s' % (m.get('ok'), m.get('reason', '')))


try:
    for i, c in enumerate(CMDS):
        cmd, _, action = c.partition(':')
        print('>> %s (%s)' % (cmd, action or 'tap'))
        t0 = time.time()
        msg = {'plugin_id': 'sky-q', 'device_id': 'skyq-live', 'id': 'r%d' % i, 'command': cmd,
               'action': action or 'tap', 'ts': int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000),
               'config': {'host': HOST}}
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.sendto(json.dumps(msg).encode(), sock)
        s.close()
        drain(2.5 if not action or action == 'release' else 0.15)
finally:
    proc.terminate()
    proc.wait(timeout=5)
    print('--- plugin log')
    print(open(log).read().rstrip())
