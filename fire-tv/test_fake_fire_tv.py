"""fire-tv against a fake Fire TV: the DIAL service (18009) and the HTTPS remote service (18080).
The fake knows only the documented routes and refuses the rest."""
import http.server
import json
import os
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import threading
import time

binary, work = sys.argv[1], Path(sys.argv[2])
work.mkdir(parents=True, exist_ok=True)
sock = str(work / 'tv.sock')
status = Path('/tmp/plugins/fire-tv.status')
host = '127.0.0.1'
record = work / (host + '.pair')
token = 'FixtureOnly_123'
events = []
mode = 'ok'
ACTIONS = ('dpad_up', 'dpad_down', 'dpad_left', 'dpad_right', 'select', 'home', 'back', 'menu', 'sleep')


def known(path, body):
    """The status code of an authorized command"""
    if path.startswith('/v1/FireTV?action='):
        return 200 if path.split('=')[1] in ACTIONS else 400
    if path == '/v1/media?action=play':
        return 200
    if path == '/v1/media?action=scan':
        return 200 if json.loads(body)['direction'] in ('forward', 'backward') else 400
    if path.startswith('/v1/FireTV/app/') or path == '/v1/FireTV/text':
        return 200
    if path == '/v1/FireTV/keyboard':
        return 404 if mode == 'old' else 200
    return 404


class TV(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        client = self.headers.get('X-Client-Token')
        events.append((self.path, body, client))
        data = b''
        chunked = False
        code = 200
        if self.server.server_port == 18009:
            assert self.path == '/apps/FireTVRemote' and not client and not body
            assert not self.headers.get('X-Api-Key')
        else:
            assert self.headers['X-Api-Key'] == '0987654321'
            assert self.headers['Content-Type'] == 'application/json; charset=utf-8'
            if self.path == '/v1/FireTV/pin/display':
                assert not client and json.loads(body)['friendlyName'] == 'Harmony-NG'
            elif self.path == '/v1/FireTV/pin/verify':
                assert not client
                if json.loads(body)['pin'] != '0123':
                    code = 403
                else:
                    data = json.dumps({'description': token}).encode()
                    if mode == 'bad':
                        data = b'{"description":"bad\\r\\nheader"}'
                    chunked = mode == 'chunked'
            else:
                assert client == token
                code = 401 if mode == 'reject' else known(self.path, body)
        self.send_response(code)
        if chunked:
            self.send_header('Transfer-Encoding', 'chunked')
            data = b'4\r\n' + data[:4] + b'\r\n%x\r\n' % (len(data)-4) + data[4:] + b'\r\n0\r\n\r\n'
        else:
            self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        if data:
            self.wfile.write(data)


def change_key():
    cert, key = str(work/'fake.crt'), str(work/'fake.key')
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                    '-keyout', key, '-out', cert, '-days', '1', '-subj', '/CN=localhost'],
                   check=True, stderr=subprocess.DEVNULL)
    context.load_cert_chain(cert, key)


def wait(condition):
    for _ in range(500):
        assert proc.poll() is None
        if condition():
            return
        time.sleep(.01)
    raise AssertionError('timeout waiting for plugin')


def send(command, action='tap', **kwargs):
    msg = dict(host=host, command=command, action=action)
    if command != 'pair':
        msg['config'] = {'host': msg.pop('host')}
    msg.update(kwargs)
    sender.sendto(json.dumps(msg).encode(), sock)


def ask(command, action='tap', **kwargs):
    """The plugin's reply to a command"""
    send(command, action, id='r1', **kwargs)
    reply = json.loads(hub.recv(4096))
    assert reply['id'] == 'r1'
    return reply


def paths():
    return [e[0] for e in events]


def pair(stage, pin=None, **kwargs):
    status.unlink(missing_ok=True)
    if pin is None:
        send('pair', 'start_pair', **kwargs)
    else:
        send('pair', 'finish_pair', pin=pin, **kwargs)
    wait(status.exists)
    result = json.loads(status.read_text())
    assert result['stage'] == stage and result['ok'] == (stage != 'error'), result
    assert token not in str(result) and '0123' not in str(result)


def launch():
    return subprocess.Popen([binary, sock], env=dict(os.environ, HARMONY_PLUGIN_DATA=str(work), HARMONY_HUB_SOCKET=str(work / 'hub.sock')),
                            stdout=log, stderr=subprocess.STDOUT)


context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
context.maximum_version = ssl.TLSVersion.TLSv1_2
change_key()
servers = [http.server.HTTPServer((host, port), TV) for port in (18009, 18080)]
servers[1].socket = context.wrap_socket(servers[1].socket, server_side=True)
for server in servers:
    threading.Thread(target=server.serve_forever, daemon=True).start()
sender = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(str(work / 'hub.sock'))
hub.settimeout(20)
log = (work/'plugin.log').open('w')
proc = launch()
try:
    wait(lambda: os.path.exists(sock))
    assert 'not paired' in ask('Home')['reason']
    pair('error', '0123')
    pair('error', host='../invalid')
    assert not events
    pair('pin')
    pair('error', '0123', host='127.0.0.2')
    pair('error', '123')
    assert len(events) == 2
    pair('error', '9999')
    assert not record.exists()
    mode = 'bad'
    pair('error', '0123')
    assert not record.exists()
    mode = 'chunked'
    pair('done', '0123')
    assert record.stat().st_mode & 0o777 == 0o600
    saved = record.read_bytes()
    proc.terminate()
    proc.wait(timeout=4)
    proc = launch()
    wait(lambda: os.path.exists(sock))
    mode = 'ok'
    events.clear()
    send('Home', 'press')
    send('Home', 'repeat')
    send('Home', 'release')
    send('unknown')
    send('Back')
    wait(lambda: len(events) >= 2)
    assert [e[0] for e in events] == ['/v1/FireTV?action=home', '/v1/FireTV?action=back']
    # a held arrow repeats, unless the repeat waited too long
    events.clear()
    for action in ('press', 'repeat', 'release'):
        send('DirectionUp', action)
    send('DirectionUp', 'repeat', ts=1)
    assert ask('Back')['ok']
    assert paths() == ['/v1/FireTV?action=dpad_up'] * 2 + ['/v1/FireTV?action=back']

    # every command of the manifest is one the service knows (the fake's MAC is not in ARP)
    manifest = json.loads(Path(__file__).with_name('manifest.json').read_text())
    commands = manifest['device_definition']['default_commands']
    for cmd in commands:
        assert cmd['keyCode'] == 'PLUGIN:fire-tv:' + cmd['name']
        if cmd['name'] == 'WakeOnLan':
            assert not ask(cmd['name'])['ok']
            continue
        events.clear()
        reply = ask(cmd['name'])
        assert reply['ok'], (cmd, reply)
        assert len(events) == 1 and events[0][2] == (None if cmd['name'] == 'PowerOn' else token), events

    events.clear()
    assert ask('app:Kodi')['ok'] and ask('launch:com.example.tv')['ok']
    assert paths() == ['/v1/FireTV/app/org.xbmc.kodi', '/v1/FireTV/app/com.example.tv']
    for bad in ('app:a/../b', 'app:', 'app:x\r\nX-Evil: 1', 'VolumeUp', 'nonsense'):
        assert not ask(bad)['ok'], bad
    assert len(events) == 2

    events.clear()
    text = 'say "hi" \u00e9'
    assert ask('text:' + text)['ok']
    assert paths() == ['/v1/FireTV/keyboard'] and json.loads(events[0][1])['text'] == text
    mode = 'old'  # older firmware has only /text
    events.clear()
    assert ask('text:abc')['ok'] and paths() == ['/v1/FireTV/keyboard', '/v1/FireTV/text']
    mode = 'ok'

    # asleep: the remote service is down until DIAL wakes it
    def api_down():
        servers[1].shutdown()
        servers[1].server_close()

    def api_up():
        servers[1] = http.server.HTTPServer((host, 18080), TV)
        servers[1].socket = context.wrap_socket(servers[1].socket, server_side=True)
        threading.Thread(target=servers[1].serve_forever, daemon=True).start()

    api_down()
    events.clear()
    assert ask('PowerOff')['ok'] and not events, 'a sleeping device is not woken to sleep'
    assert ask('PowerToggle')['ok'] and paths() == ['/apps/FireTVRemote']
    events.clear()
    assert 'no answer' in ask('Home')['reason'] and paths() == ['/apps/FireTVRemote']
    events.clear()
    timer = threading.Timer(.7, api_up)
    timer.start()
    assert ask('Home')['ok'], 'the command goes out once the service is up'
    timer.join()
    assert paths() == ['/apps/FireTVRemote', '/v1/FireTV?action=home']
    assert ask('PowerToggle')['ok'] and paths()[-1] == '/v1/FireTV?action=sleep'

    # fully off: Wake-on-LAN, then DIAL until the device is there
    api_down()
    servers[0].shutdown()
    servers[0].server_close()
    assert 'MAC' in ask('PowerOn')['reason']
    (work / ('mac-' + host)).write_text('02:00:00:00:00:01')
    events.clear()
    reply = ask('PowerOn')
    if reply['ok']:  # a sandbox without a broadcast route cannot send the packet
        servers[0] = http.server.HTTPServer((host, 18009), TV)
        threading.Thread(target=servers[0].serve_forever, daemon=True).start()
        wait(lambda: paths() == ['/apps/FireTVRemote'])
    else:
        servers[0] = http.server.HTTPServer((host, 18009), TV)
        threading.Thread(target=servers[0].serve_forever, daemon=True).start()
    api_up()

    mode = 'reject'
    assert 'pair again' in ask('Menu')['reason']
    mode = 'ok'
    pair('pin')
    change_key()
    events.clear()
    assert 'pair again' in ask('Home')['reason']
    pair('error', '0123')
    assert not events and record.read_bytes() == saved, 'nothing is sent to a TV with another key'
    pair('pin')
    pair('done', '0123')
    assert record.read_bytes() != saved and ask('Home')['ok']
    print('Fire TV PIN, TLS key change, persistence, rejection and', len(commands), 'commands passed')
finally:
    proc.terminate()
    proc.wait(timeout=4)
    log.close()
    sender.close()
    hub.close()
    status.unlink(missing_ok=True)
    for server in servers:
        server.shutdown()
        server.server_close()
assert token not in (work/'plugin.log').read_text() and '0123' not in (work/'plugin.log').read_text()
