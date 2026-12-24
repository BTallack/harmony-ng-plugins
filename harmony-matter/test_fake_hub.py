#!/usr/bin/env python3
"""End-to-end test of the harmony-matter plugin against a fake Hub (HTTP API and /ws event stream).

Usage: test_fake_hub.py <harmony-matter binary> <work dir>

  1. bin/run writes the default configuration on a first start.
  2. The "Matter buttons" device is created and the free smart-home keys are bound; a key bound to
     something else, and a remote without such keys, stay as they are.
  3. The pairing dialog ("pair" command) answers with the setup code, the same one every time.
  4. A key press becomes Matter switch events.
  5. A changed activity list restarts the bridge; known activities keep their endpoints.
  6. A second start sets nothing up again, writes no endpoint file and gives the same code.
  7. The Hub's radio service starts after the plugin: the buttons are there from the start, and the
     keys are bound once it runs. On a first start the bridge restarts to add them.
  8. An activity name with outer spaces does not restart the bridge, and a list that differs at every
     read cannot make it restart without end.
  9. A Matter port that another program has gives a clear message; another port can be set.

The Matter side needs IPv6: without it only 1 and 2 run. No Home app takes part.
"""
import base64
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
from fake_ws import GUID, Conn, Plugin, check, failures, wait_for  # noqa: E402

PORT = 18092
OTHER = {'type': 'command', 'action': 'device_cmd', 'deviceId': '9', 'command': 'Lamp'}


class Hub:
    def __init__(self):
        self.activities = [{'id': '1', 'name': 'Watch TV'}, {'id': '2', 'name': 'Play Xbox'}]
        self.devices = [{'id': '9', 'name': 'Lamp', 'commands': [{'name': 'Lamp'}]}]
        self.maps = {'1': {'activities': {'-1': {'Ha2': OTHER}}}, '2': {'activities': {'-1': {}}},
                     '3': {'activities': {'1': {'Menu': OTHER}, 'default': {'Mute': OTHER}}}}
        self.radio = True
        self.flapping = False
        self.reads = 0
        self.saves = []
        self.streams = []


hub = Hub()


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def answer(self, value):
        body = json.dumps(value).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def slot(self):
        return self.path.split('slot=')[1]

    def do_GET(self):
        idle = {'activity': '-1', 'state': 0, 'busy': False, 'queued': None, 'sending': False}
        if self.path == '/ws':
            return self.stream(idle)
        if self.path == '/api/activities':
            if hub.flapping:
                hub.reads += 1
                return self.answer({'activities': [{'id': '1', 'name': 'Watch TV %d' % hub.reads}]})
            return self.answer({'activities': hub.activities})
        if self.path == '/api/current_activity':
            return self.answer(idle)
        if self.path == '/api/devices':
            return self.answer({'devices': hub.devices})
        if self.path == '/api/rf/status':
            if not hub.radio:  # hub_daemon's answer while hub_rf does not run
                return self.answer({'ok': 1, 'running': 0, 'slots': [{'slot': n, 'active': 0} for n in range(1, 7)]})
            return self.answer({'running': True, 'slots': [{'slot': 1, 'model': 'companion', 'active': True},
                                                           {'slot': 2, 'model': 'ultimate_one', 'active': True},
                                                           {'slot': 3, 'model': 'elite', 'active': True}]})
        if self.path.startswith('/api/rf-mapping?'):
            return self.answer(hub.maps[self.slot()])
        if self.path == '/api/status':
            with open(os.path.join(HERE, 'tests', 'fixtures', 'status.json')) as f:
                return self.answer(json.load(f))
        self.send_error(404)

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        hub.saves.append((self.path, body))
        if self.path == '/api/device-save':
            hub.devices.append(dict(body, id='20'))
            return self.answer({'ok': True, 'deviceId': '20'})
        if self.path.startswith('/api/rf-mapping-save?'):
            hub.maps[self.slot()] = body
            return self.answer({'ok': True})
        self.send_error(404)

    def stream(self, idle):
        key = self.headers['Sec-WebSocket-Key'] + GUID
        self.send_response(101)
        self.send_header('Upgrade', 'websocket')
        self.send_header('Connection', 'Upgrade')
        self.send_header('Sec-WebSocket-Accept', base64.b64encode(hashlib.sha1(key.encode()).digest()).decode())
        self.end_headers()
        conn = Conn(self.connection, self.path)
        conn.send({'type': 'snapshot', 'activity_state': dict(idle, type='activity_state')})
        hub.streams.append(conn)
        try:
            while self.connection.recv(4096):
                pass
        except OSError:
            pass
        conn.closed = True
        self.close_connection = True


def start(run, work):
    """The plugin as hub_daemon starts it: its socket as $1 and in HARMONY_SOCKET"""
    sock = os.path.join(work, 'harmony-matter.sock')
    plugin = Plugin(run, work, 'harmony-matter', {'HARMONY_SOCKET': sock})
    plugin.status_path = os.path.join(work, 'harmony-matter.status')
    return plugin


def pair(plugin):
    plugin.clear_status()
    plugin.send('pair', action='start_pair')
    return plugin.status() or {}


def endpoints(plugin):
    plugin.log.flush()
    with open(plugin.log_path) as f:
        return re.findall(r'endpoint (\d+): This hub "(.*)"', f.read())


def main():
    binary, logs = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    # a socket's path has at most 107 characters, which the work dir can exceed on its own
    with tempfile.TemporaryDirectory() as work:
        try:
            run_checks(binary, work)
        finally:
            if os.path.exists(os.path.join(work, 'plugin.log')):
                shutil.copy(os.path.join(work, 'plugin.log'), logs)


def run_checks(binary, work):
    threading.Thread(target=ThreadingHTTPServer(('127.0.0.1', PORT), Handler).serve_forever, daemon=True).start()
    os.makedirs(os.path.join(work, 'bin'), exist_ok=True)
    run = os.path.join(work, 'bin', 'run')
    shutil.copy(os.path.join(HERE, 'bin', 'run'), run)
    os.chmod(run, 0o755)

    # 1. the default configuration: checked with a program that does nothing, then with the fake Hub's port
    fake = os.path.join(work, 'bin', 'harmony-matter')
    with open(fake, 'w') as f:
        f.write('#!/bin/sh\nexit 0\n')
    os.chmod(fake, 0o755)
    data = os.path.join(work, 'data')
    subprocess.run([run, 'unused'], env=dict(os.environ, HARMONY_PLUGIN_DATA=data), check=True)
    config = os.path.join(data, 'config.toml')
    with open(config) as f:
        text = f.read()
    check('bin/run writes a configuration for this Hub', 'host = "127.0.0.1"' in text)
    with open(config, 'a') as f:
        f.write('port = %d\n' % PORT)
    shutil.copy(binary, fake)

    # 2. the remote's keys
    plugin = start(run, work)
    check('the key maps are saved', wait_for(lambda: sum('rf-mapping-save' in p for p, _ in hub.saves) == 2, 10))
    device = next((b for p, b in hub.saves if p == '/api/device-save'), {})
    check('the device has six buttons', [c['name'] for c in device.get('commands', [])] == ['Button%d' % n for n in range(1, 7)])
    keys = hub.maps['1']['activities']['-1']
    check('the free keys are bound to it', keys.get('Ha1', {}).get('command') == 'Button1' and
          keys.get('RockerDown', {}).get('deviceId') == '20')
    check('a key bound to something else stays', keys.get('Ha2') == OTHER)
    third = hub.maps['3']['activities']
    check('a map that uses "default" gets them there, and no "-1" entry',
          third['default'].get('Ha1', {}).get('command') == 'Button1' and third['default'].get('Mute') == OTHER and
          '-1' not in third)
    check('a remote without the keys is left alone', hub.maps['2'] == {'activities': {'-1': {}}})

    try:
        socket.socket(socket.AF_INET6, socket.SOCK_DGRAM).close()
    except OSError:
        plugin.stop()
        print('  SKIP the Matter side: this machine has no IPv6')
        return

    # 3. pairing
    check('connected to the Hub', wait_for(lambda: hub.streams, 10))
    first = pair(plugin)
    code = re.search(r'\d{4}-\d{3}-\d{4}', first.get('message', ''))
    check('the pairing dialog gets a code', first.get('stage') == 'done' and code)
    check('and a text for the QR code', first.get('qr', '').startswith('MT:'))
    check('and the same one on a second try', pair(plugin).get('message') == first.get('message'))

    # 4. a key
    plugin.send('Button1', action='press')
    plugin.send('Button1', action='release')
    check('a key press becomes switch events', wait_for(lambda: plugin.logged('button 1: InitialPress'), 5))

    # 5. another activity
    known = endpoints(plugin)
    check('both activities have an endpoint', sorted(n for _, n in known) == ['Play Xbox', 'Watch TV'])
    hub.activities.insert(0, {'id': '3', 'name': 'Listen to Music'})
    streams = len(hub.streams)
    hub.streams[-1].send({'type': 'config_changed', 'files': ['activities']})
    check('a changed activity list restarts the bridge', wait_for(lambda: len(hub.streams) > streams, 15))
    now = endpoints(plugin)[len(known):]
    check('the new activity gets a new endpoint, the others keep theirs',
          set(known) < set(now) and [n for e, n in now if e not in dict(known)] == ['Listen to Music'])
    check('the restarted bridge answers', pair(plugin).get('message') == first.get('message'))
    plugin.stop()

    # 6. the next start
    saves, streams = len(hub.saves), len(hub.streams)
    registry = os.stat(os.path.join(data, 'endpoints'))
    plugin = start(run, work)
    check('starts again', wait_for(lambda: len(hub.streams) > streams, 15))
    check('sets nothing up twice', len(hub.saves) == saves)
    check('writes no endpoint file', os.stat(os.path.join(data, 'endpoints')).st_mtime_ns == registry.st_mtime_ns)
    check('keeps its pairing code', code and code.group() in pair(plugin).get('message', ''))
    plugin.stop()

    # 7. the radio service starts later
    button = 'button "Light 1"'
    hub.radio = False
    del hub.maps['1']['activities']['-1']['Ha1']
    streams = len(hub.streams)
    plugin = start(run, work)
    check('starts without the radio service', wait_for(lambda: len(hub.streams) > streams, 15))
    check('the buttons are there all the same', plugin.logged(button))
    hub.radio = True
    check('the key is bound once it runs', wait_for(lambda: 'Ha1' in hub.maps['1']['activities']['-1'], 15))
    time.sleep(1)
    check('without a restart', len(hub.streams) == streams + 1)
    plugin.stop()
    os.unlink(os.path.join(data, 'buttons'))
    hub.radio = False
    streams = len(hub.streams)
    plugin = start(run, work)
    check('a first start without it has no buttons yet',
          wait_for(lambda: len(hub.streams) > streams, 15) and not plugin.logged(button))
    hub.radio = True
    check('and gets them once it runs', wait_for(lambda: plugin.logged(button), 20))
    plugin.stop()

    # 8. no restart without end
    hub.activities[0]['name'] = '  Listen to Music '
    streams = len(hub.streams)
    plugin = start(run, work)
    check('starts with outer spaces in a name', wait_for(lambda: len(hub.streams) > streams, 15))
    time.sleep(3)
    check('and does not restart', len(hub.streams) == streams + 1 and plugin.proc.poll() is None)
    plugin.stop()
    hub.flapping = True
    streams = len(hub.streams)
    plugin = start(run, work)
    time.sleep(8)
    check('restarts in a row wait longer each time', 2 <= len(hub.streams) - streams <= 4)
    plugin.stop()
    hub.flapping = False

    # 9. the port
    with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as other:
        other.bind(('::', 5540))
        plugin = start(run, work)
        check('a port in use ends the plugin', wait_for(lambda: plugin.proc.poll() is not None, 15))
        check('with a clear message', plugin.logged('UDP port 5540 is already used'))
        plugin.stop()
        with open(config) as f:
            text = f.read()
        with open(config, 'w') as f:
            f.write('port = 5541\n' + text)
        streams = len(hub.streams)
        plugin = start(run, work)
        check('another port works', wait_for(lambda: len(hub.streams) > streams, 15) and plugin.proc.poll() is None)
        plugin.stop()


main()
if failures:
    sys.exit('%d checks failed: %s' % (len(failures), ', '.join(failures)))
print('[+] harmony-matter: all checks passed')
