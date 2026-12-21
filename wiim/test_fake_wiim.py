#!/usr/bin/env python3
"""wiim against a fake WiiM (LinkPlay HTTP API over TLS, kept alive as lighttpd does) and a fake
Hub (its device list on 127.0.0.1:18089 and its report socket). The plugin is built with
-DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DSTATE_POLL_MS=700 -DHEARTBEAT_MS=3000
-DOFFLINE_POLL_MS=700 -DWIIM_TIMEOUT_MS=800 -DSOURCE_GAP_MS=1000. Usage: test_fake_wiim.py <bin> <work>"""
import http.server, json, os, socket, ssl, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, make_cert, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT = 18089
os.makedirs(WORK, exist_ok=True)


class Wiim:
    def __init__(self):
        self.calls, self.conns = [], 0
        self.vol, self.mute, self.status, self.mode, self.vendor = 20, 0, 'stop', '5', 'CAST'
        self.down = False
        wiim = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def setup(self):
                wiim.conns += 1
                super().setup()

            def do_GET(self):
                if wiim.down:
                    self.close_connection = True
                    return
                cmd = self.path.split('command=', 1)[1] if 'command=' in self.path else ''
                wiim.calls.append(cmd)
                body = wiim.answer(cmd).encode()
                self.send_response(200)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *a):
                pass

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        self.srv.daemon_threads = True
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(*make_cert(WORK, 'wiim'))
        self.srv.socket = ctx.wrap_socket(self.srv.socket, server_side=True)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def answer(self, cmd):
        if cmd == 'getStatusEx':
            return json.dumps({'DeviceName': 'WiiM Sound Test', 'project': 'WiiM_Sound', 'firmware': 'Linkplay.5.2.1'})
        if cmd == 'getPlayerStatusEx':
            return json.dumps({'status': self.status, 'vol': str(self.vol), 'mute': str(self.mute), 'mode': self.mode,
                               'vendor': self.vendor, 'Title': '41'})
        if cmd.startswith('setPlayerCmd:vol:'):
            self.vol = int(cmd.split(':')[2])
        elif cmd.startswith('setPlayerCmd:mute:'):
            self.mute = int(cmd.split(':')[2])
        elif cmd == 'setPlayerCmd:resume':
            self.status = 'play'
        elif cmd == 'setPlayerCmd:pause':
            self.status = 'pause'
        elif cmd.startswith('setPlayerCmd:switchmode:line-in'):
            self.mode, self.vendor = '40', ''
        elif cmd == 'bogus':
            return 'unknown command'
        return 'OK'

    def sets(self):
        return [c for c in self.calls if not c.startswith('get')]


wiim = Wiim()
DEV = {'id': '7', 'name': 'Kitchen', 'plugin': 'wiim', 'stateSource': 'plugin',
       'config': {'host': '127.0.0.1', 'port': wiim.port, 'https': True}}


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = json.dumps({'devices': [DEV, {'id': '1', 'name': 'TV', 'commands': [{'name': 'x'}]}]}).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


hub = http.server.ThreadingHTTPServer(('127.0.0.1', HUB_PORT), HubApi)
threading.Thread(target=hub.serve_forever, daemon=True).start()

hub_sock_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_sock_path):
    os.unlink(hub_sock_path)
hub_sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub_sock.bind(hub_sock_path)
hub_sock.settimeout(0.1)
reports, replies = [], {}


def read_hub():
    while True:
        try:
            m = json.loads(hub_sock.recv(65536))
        except socket.timeout:
            continue
        except OSError:
            return
        if 'reporter' in m:
            reports.append(m)
        elif 'id' in m:
            replies[m['id']] = m


threading.Thread(target=read_hub, daemon=True).start()


def last_state():
    for r in reversed(reports):
        for s in r['states']:
            if s['device'] == '7':
                return s
    return None


p = Plugin(BIN, WORK, 'wiim', {'HARMONY_HUB_SOCKET': hub_sock_path})
cfg = dict(DEV['config'], volume_step=2, hold_step=3, max_volume=30)
n = [0]


def send(cmd, action='tap', **kw):
    n[0] += 1
    rid = str(n[0])
    p.send(cmd, action, id=rid, device_id='7', host='127.0.0.1', config=cfg, **kw)
    return rid


def reply(rid):
    return wait_for(lambda: replies.get(rid), 4)


print('[*] check')
p.clear_status()
p.send('pair', 'start_pair', host='127.0.0.1', port=wiim.port)
st = p.status()
check('check finds the device', st and st['ok'] and st['stage'] == 'done' and 'WiiM Sound Test' in st['message'])

print('[*] state from the Hub list')
s = wait_for(last_state, 6)
check('state reported before any command', s and s['available'] and s['power'] == 'on')
check('volume 0.20, idle, Chromecast', s and s['volume'] == 0.2 and s['playing'] == 'idle' and s['app'] == 'Chromecast')

print('[*] commands')
check('Play', reply(send('Play'))['ok'] and 'setPlayerCmd:resume' in wiim.calls)
check('state follows Play', wait_for(lambda: (last_state() or {}).get('playing') == 'playing', 5))
wiim.calls.clear()
r = send('VolumeUp', 'press')
check('VolumeUp press steps 2', reply(r)['ok'] and wait_for(lambda: wiim.vol == 22))
send('VolumeUp', 'repeat')
send('VolumeUp', 'repeat')
check('repeats step hold_step', wait_for(lambda: wiim.vol == 28))
send('VolumeUp', 'repeat')
check('max_volume stops the volume', wait_for(lambda: wiim.vol == 30))
send('VolumeUp', 'repeat')
send('VolumeUp', 'release')
time.sleep(0.5)
check('no step over max_volume', wiim.vol == 30 and 'setPlayerCmd:vol:31' not in wiim.calls)
send('VolumeDown', 'repeat', ts=1)  # waited too long in the queue
time.sleep(0.4)
check('stale repeat dropped', wiim.vol == 30)
wiim.vol = 10  # changed in the app
time.sleep(3.2)
check('VolumeDown reads the volume again first', reply(send('VolumeDown'))['ok'] and wait_for(lambda: wiim.vol == 8))
check('SetVolume', reply(send('SetVolume', value=25))['ok'] and wiim.vol == 25)
check('SetVolume capped at max_volume', reply(send('SetVolume', value=90))['ok'] and wiim.vol == 30)
check('MuteToggle on', reply(send('MuteToggle'))['ok'] and wiim.mute == 1)
check('MuteToggle off', reply(send('MuteToggle'))['ok'] and wiim.mute == 0)
check('MuteOn, then MuteToggle unmutes', reply(send('MuteOn'))['ok'] and wiim.mute == 1
      and reply(send('MuteToggle'))['ok'] and wiim.mute == 0)
k = len(wiim.calls)
r13, r0 = reply(send('Preset13')), reply(send('Preset', value=0))
check('presets outside 1-12 refused without a request', r13['ok'] is False and r13.get('reason') == 'preset must be 1 to 12'
      and r0['ok'] is False and r0.get('reason') == 'preset must be 1 to 12' and len(wiim.calls) == k)
check('Preset3', reply(send('Preset3'))['ok'] and 'MCUKeyShortClick:3' in wiim.calls)
# source switches are spaced SOURCE_GAP_MS (1 s in this build): the next ones wait their turn
check('Preset with value', reply(send('Preset', value=11))['ok'] and wait_for(lambda: 'MCUKeyShortClick:11' in wiim.calls, 3))
check('InputLineIn', reply(send('InputLineIn'))['ok'] and wait_for(lambda: 'setPlayerCmd:switchmode:line-in' in wiim.calls, 3))
check('source Line In in the state', wait_for(lambda: (last_state() or {}).get('app') == 'Line In', 5))
check('Input:<mode>', reply(send('Input:HDMI'))['ok'] and wait_for(lambda: 'setPlayerCmd:switchmode:HDMI' in wiim.calls, 3))
time.sleep(1.3)
k = len(wiim.calls)
ok = all(reply(send('Preset%d' % n))['ok'] for n in (1, 2, 3))
time.sleep(2.5)
sw = [c for c in wiim.calls[k:] if c.startswith('MCUKeyShortClick')]
check('quick presets: the first, then only the last', ok and sw == ['MCUKeyShortClick:1', 'MCUKeyShortClick:3'])
time.sleep(1.3)
k = len(wiim.calls)
send('Preset5'); send('Preset6'); reply(send('Pause'))
time.sleep(1.8)
check('Pause drops a waiting switch', 'MCUKeyShortClick:5' in wiim.calls[k:] and 'MCUKeyShortClick:6' not in wiim.calls[k:])
check('Raw command URL-encoded', reply(send('Raw:EQLoad:Bass Booster'))['ok'] and 'EQLoad:Bass%20Booster' in wiim.calls)
check('device refusal is a failure', reply(send('Raw:bogus'))['ok'] is False)
check('unknown command refused', reply(send('Frobnicate'))['ok'] is False)
check('PowerOff pauses', reply(send('PowerOff'))['ok'] and wiim.calls[-1] == 'setPlayerCmd:pause')
calls = len(wiim.calls)
cfg['pause_on_power_off'] = False
check('PowerOff without pause sends nothing', reply(send('PowerOff'))['ok'] and len(wiim.calls) == calls)
check('PowerOn sends nothing', reply(send('PowerOn'))['ok'] and len(wiim.calls) == calls)
check('connections kept alive', wiim.conns < len(wiim.calls) / 2)
print('    %d requests over %d connections' % (len(wiim.calls), wiim.conns))

print('[*] offline')
wiim.down = True
wiim.srv.shutdown()
wiim.srv.socket.close()
check('offline reported', wait_for(lambda: (last_state() or {}).get('available') is False, 8))
check('command to an offline device fails', reply(send('Play'))['ok'] is False)

print('[*] heartbeat and stop')
k = len(reports)
time.sleep(3.5)
check('heartbeat', len(reports) > k)
check('stops on SIGTERM', p.stop() == 0)
hub.shutdown()
hub_sock.close()
if failures:
    print('[-] %d failed: %s' % (len(failures), ', '.join(failures)))
    sys.exit(1)
print('[+] wiim: all passed')
