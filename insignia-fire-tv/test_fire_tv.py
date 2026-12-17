"""Integration test using the Hub datagram protocol and two local HTTP services."""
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
status = Path('/tmp/plugins/insignia-fire-tv.status')
host = '127.0.0.1'
record = work / (host + '.pair')
token = 'FixtureOnly_123'
events = []
mode = 'ok'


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
                if mode == 'reject':
                    code = 401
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
    return subprocess.Popen([binary, sock], env=dict(os.environ, HARMONY_PLUGIN_DATA=str(work)),
                            stdout=log, stderr=subprocess.STDOUT)


context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
context.maximum_version = ssl.TLSVersion.TLSv1_2
change_key()
servers = [http.server.HTTPServer((host, port), TV) for port in (18009, 18080)]
servers[1].socket = context.wrap_socket(servers[1].socket, server_side=True)
for server in servers:
    threading.Thread(target=server.serve_forever, daemon=True).start()
sender = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
log = (work/'plugin.log').open('w')
proc = launch()
try:
    wait(lambda: os.path.exists(sock))
    send('Home')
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
    manifest = json.loads(Path(__file__).with_name('manifest.json').read_text())
    commands = manifest['device_definition']['default_commands']
    for i, cmd in enumerate(commands, 3):
        assert cmd['keyCode'] == 'PLUGIN:insignia-fire-tv:' + cmd['name']
        send(cmd['name'])
        wait(lambda: len(events) == i)
        assert events[-1][2] == token
        if cmd['name'].startswith('Skip'):
            assert json.loads(events[-1][1])['direction'] in ('forward', 'backward')
    mode = 'reject'
    send('Menu')
    wait(lambda: len(events) == len(commands)+3)
    mode = 'ok'
    pair('pin')
    assert events[-3][0].endswith('action=menu')
    change_key()
    count = len(events)
    send('Home')
    pair('error', '0123')
    assert len(events) == count and record.read_bytes() == saved
    pair('pin')
    pair('done', '0123')
    assert record.read_bytes() != saved
    print('Fire TV PIN, TLS key change, persistence, rejection and', len(commands), 'commands passed')
finally:
    proc.terminate()
    proc.wait(timeout=4)
    log.close()
    sender.close()
    status.unlink(missing_ok=True)
    for server in servers:
        server.shutdown()
        server.server_close()
assert token not in (work/'plugin.log').read_text() and '0123' not in (work/'plugin.log').read_text()
