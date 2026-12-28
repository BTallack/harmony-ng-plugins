"""A whole fake Samsung TV on 127.0.0.1 and a fake Hub, for the host tests of samsung-tv.

FakeTv(work): the remote control (wss 8002), the information page (8001), IP Control (1515, 1516
with ipc_port) and UPnP (upnp=True: 9197), all with one state, so that a command over one of them shows
in the others. Each can be missing. FakeHub(work): the device list (18089), and the replies and state reports of the plugin."""
import http.server, json, os, queue, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, wait_for  # noqa: E402
from fake_ipc import FakeIpc, RpcError  # noqa: E402
from fake_upnp import FakeUpnp  # noqa: E402

HOST = '127.0.0.1'
NO_METHOD, NOT_SUPPORTED, FAILED, REFUSED = -32601, -32001, -32002, -32003


class FakeTv:
    def __init__(self, work, ipc=True, ipc_port=1515, upnp=False):
        self.power, self.screen, self.info = 'on', 'normal', True   # screen: normal, ambient, art; info: port 8001 answers
        self.power_state = True                                     # False: the page has no PowerState (before 2018)
        self.model = 'QE65Q90RATXZT'
        self.input, self.picture, self.sound, self.speaker = 'HDMI1', 'Standard', 'Standard', 'Internal'
        self.volume, self.mute, self.app = 9, False, 'unknown'
        self.speakers = [{'deviceName': 'HW-Q90R', 'deviceId': 'ID-1'}]
        self.levels = {'backlight': 25, 'contrast': 45, 'brightness': 0, 'sharpness': 10, 'color': 25, 'tint': 0}
        self.frame = False      # The Frame: screen 'art' is its Art Mode
        self.art_standby = False    # its page says "standby" then
        self.apps = {'11101200001': 'Netflix', '111299001912': 'YouTube', '3201910019365': 'Prime Video', '9Xy.Arte': 'ARTE'}
        self.app_http, self.app_list = True, True   # port 8001 starts apps; the TV sends its list
        self.app_calls, self.launched, self.lists = [], [], 0
        self.no = {}            # method: the error code it always gives
        self.inputs = ['TV', 'HDMI1', 'HDMI2', 'HDMI3', 'HDMI4']
        self.states_speaker = True    # False: getTVStates leaves "speakerSelect" out
        self.page_cut = False         # the page comes in two parts, cut in the model's name
        self.power_off_reply = True   # False: powerOff works, but no answer comes
        self.keys, self.gets = [], 0
        self.lock = threading.Lock()
        self.remote = FakeWsServer(8002, work, tls=True, on_open=self._open, on_text=self._text)
        self.page = None
        self.page_on()
        self.ipc = FakeIpc(ipc_port, work, on_call=self.call) if ipc else None
        self.upnp = FakeUpnp(self) if upnp else None

    # --- the remote control
    def _open(self, c):
        c.send({'event': 'ms.channel.connect', 'data': {'clients': [], **({} if 'token=' in c.path else {'token': 'REMOTE'})}})

    def _text(self, c, text):
        m = json.loads(text)
        event = m['params'].get('event')
        if event == 'ed.installedApp.get':
            self.lists += 1
            if self.app_list:
                c.send({'data': {'data': [{'appId': i, 'app_type': 2, 'icon': '/opt/share/webappservice/apps_icon/FirstScreen/%s/250x250.png' % i,
                                           'is_lock': 0, 'name': n} for i, n in self.apps.items()]}, 'event': event, 'from': 'host'})
            return
        if event == 'ed.apps.launch':
            self.launched.append(m['params']['data']['appId'])
            return
        with self.lock:
            self.keys.append((time.time(), m['params'].get('Cmd'), m['params'].get('DataOfCmd'), m))
        k = m['params'].get('DataOfCmd')
        if k == 'KEY_POWER' and m['params']['Cmd'] in ('Click', 'Press'):
            self.power = 'standby' if self.power == 'on' else 'on'

    def pressed(self, since=0):
        return [(cmd, key) for t, cmd, key, _ in list(self.keys) if t > since]

    def remote_off(self):
        """The remote connection is gone: keys cannot be sent over it"""
        self.remote.srv.shutdown(socket.SHUT_RDWR)
        self.remote.srv.close()
        for c in self.remote.open_conns():
            c.close()
        time.sleep(0.2)

    # --- the information page
    def page_on(self):
        tv = self

        class H(http.server.BaseHTTPRequestHandler):
            def app(self):
                i = self.path.rsplit('/', 1)[1]
                tv.app_calls.append((self.command, i))
                code = 200 if tv.app_http and i in tv.apps else 404
                if code == 200:
                    tv.app = tv.apps[i] if self.command == 'POST' else 'unknown'
                self.send_response(code)
                self.send_header('Content-Length', '2')
                self.end_headers()
                self.wfile.write(b'{}')
            do_POST = do_DELETE = app

            def do_GET(self):
                tv.gets += 1
                body = json.dumps(tv.page_body()).encode()
                self.send_response(200)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                cut = body.index(tv.model.encode()) + 4 if tv.page_cut else len(body)
                self.wfile.write(body[:cut])
                if tv.page_cut:
                    time.sleep(0.1)
                    self.wfile.write(body[cut:])

            def log_message(self, *a):
                pass
        self.page = http.server.ThreadingHTTPServer((HOST, 8001), H)
        threading.Thread(target=self.page.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()

    def page_body(self):
        power = 'standby' if self.screen == 'art' and self.art_standby else self.power
        d = {'FrameTVSupport': 'true' if self.frame else 'false', 'PowerState': power, 'model': '19_FAKE', 'modelName': self.model, 'type': 'Samsung SmartTV'}
        if not self.power_state:
            del d['PowerState']
        return {'device': d}

    def off_network(self):
        """As a TV asleep: no port answers"""
        self.page.shutdown()
        self.page.server_close()
        self.page = None
        if self.ipc:
            self.ipc.stop()
        for c in self.remote.open_conns():
            c.close()

    def on_network(self, power='on'):
        self.power = power
        self.page_on()
        if self.ipc:
            self.ipc.start()

    # --- IP Control
    def ipc_mute(self):
        """A real TV says muteOff here while an external speaker is muted"""
        return 'muteOn' if self.mute and self.speaker == 'Internal' else 'muteOff'

    def call(self, method, p):
        if method in self.no:
            raise RpcError(self.no[method])
        one = {'pictureModeControl': 'pictureMode', 'soundModeControl': 'soundMode', 'inputSourceControl': 'inputSource',
               'speakerSelectControl': 'speakerSelect', 'directVolumeControl': 'volume', 'muteControl': 'mute'}
        levels = {n + 'Control': n for n in self.levels}
        if method == 'artModeControl':
            if not self.frame:
                raise RpcError(REFUSED)
            if p:
                self.screen = 'art' if p['artMode'] == 'artModeOn' else 'normal'
            return {'artMode': 'artModeOn' if self.screen == 'art' else 'artModeOff'}
        gone = self.screen != 'normal' and (method in levels or method in one)
        if gone:
            raise RpcError(NO_METHOD)
        if method == 'powerControl':
            if p.get('power') == 'powerOff':
                self.power = 'standby'
                if not self.power_off_reply:
                    raise OSError
            elif p.get('power') == 'powerOn':
                self.power = 'on'
            return {'power': 'powerOn' if self.power == 'on' else 'powerOff'}
        if method == 'getTVStates':
            s = {'volume': str(self.volume), 'mute': self.ipc_mute(), 'inputSource': self.input,
                 'pictureMode': self.picture, 'soundMode': self.sound}
            return dict(s, speakerSelect=self.speaker.lower()) if self.states_speaker else s
        if method == 'getVideoStates':
            return {k: str(v) for k, v in self.levels.items() if k != 'backlight'}
        if method in levels:
            n = levels[method]
            if n in p:
                if not isinstance(p[n], int):
                    raise RpcError(-32602)
                self.levels[n] = p[n]
            return {n: str(self.levels[n])}
        if method == 'inputSourceControl' and p:
            if p['inputSource'] not in self.inputs:
                raise RpcError(REFUSED)
            self.input = p['inputSource']
        elif method == 'pictureModeControl' and p:
            if p['pictureMode'] not in ('Standard', 'Movie', 'Dynamic', 'Natural', 'Entertainment'):
                raise RpcError(FAILED)
            self.picture = p['pictureMode']
        elif method == 'soundModeControl' and p:
            if p['soundMode'] not in ('Standard', 'Amplify'):
                raise RpcError(REFUSED)
            self.sound = p['soundMode']
        elif method == 'speakerSelectControl' and p:
            if p['speakerSelect'] != 'Internal':
                raise RpcError(REFUSED)
            self.speaker = 'Internal'
        elif method == 'externalSpeakerControl':
            if p:
                if p not in self.speakers:
                    raise RpcError(FAILED)
                self.speaker = 'External'
            return self.speakers or {}
        elif method == 'directVolumeControl' and p or method == 'muteControl' and p:
            if self.speaker != 'Internal' and method == 'directVolumeControl':
                raise RpcError(REFUSED)
            if 'volume' in p:
                self.volume = int(p['volume'])
            elif self.speaker == 'Internal' or p['mute'] == 'muteOn':
                self.mute = p['mute'] == 'muteOn'
        elif method == 'volumeUpDnControl':
            if 'control' not in p:
                raise RpcError(NO_METHOD)
            self.volume += 1 if p['control'] == 'volumeUp' else -1
            return p
        elif method == 'directAccessControl':
            if p:
                self.app = p['applicationName']
            return {'applicationName': self.app}
        elif method == 'remoteKeyControl':
            return p
        if method not in one:
            raise RpcError(NO_METHOD)
        v = {'pictureMode': self.picture, 'soundMode': self.sound, 'inputSource': self.input, 'speakerSelect': self.speaker,
             'volume': str(self.volume), 'mute': self.ipc_mute()}[one[method]]
        return {one[method]: v}


class FakeHub:
    def __init__(self, work, devices=()):
        self.devices, self.replies, self.reports, self.asked = list(devices), queue.Queue(), [], 0
        self.on_ir = lambda body: 404     # POST /api/ir-send: its answer
        self.states, self.states_asked, self.states_wait = [], 0, 0   # GET /api/device-state; the wait: seconds until it answers
        self.path = os.path.join(work, 'hub.sock')
        os.makedirs(work, exist_ok=True)
        if os.path.exists(self.path):
            os.unlink(self.path)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(self.path)
        threading.Thread(target=self._read, daemon=True).start()
        hub = self

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == '/api/device-state':
                    hub.states_asked += 1
                    body = json.dumps({'ok': True, 'devices': hub.states}).encode()
                    time.sleep(hub.states_wait)
                else:
                    hub.asked += 1
                    body = json.dumps({'devices': hub.devices}).encode()
                self.send_response(200)
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
                self.send_response(hub.on_ir(body) if self.path == '/api/ir-send' else 404)
                self.end_headers()
                self.wfile.write(b'{}')

            def log_message(self, *a):
                pass
        threading.Thread(target=http.server.ThreadingHTTPServer((HOST, 18089), H).serve_forever, daemon=True).start()

    def _read(self):
        while True:
            m = json.loads(self.sock.recv(8192))
            if 'reporter' in m:
                self.reports.append((time.time(), {s['device']: s for s in m['states']}))
            else:
                self.replies.put((time.time(), m))


class Remote:
    """Sends commands as the Hub does, and waits for the reply"""

    def __init__(self, plugin, hub, **config):
        self.p, self.hub, self.n = plugin, hub, 0
        self.cfg = dict({'host': HOST, 'port': 8002, 'mac': ''}, **config)
        self.took = 0

    def __call__(self, command, action='tap', timeout=6, **fields):
        """The reply: True, the reason of a refusal, or None when none came"""
        self.n += 1
        t = time.time()
        self.p.send(command, action, id=str(self.n), device_id='1', config=self.cfg, **fields)
        while True:
            try:
                at, r = self.hub.replies.get(timeout=max(0.01, t + timeout - time.time()))
            except queue.Empty:
                return None
            if r['id'] == str(self.n):
                self.took = at - t
                return True if r['ok'] else r.get('reason')


def state_of(i, volume=None, muted=None, power='on', **more):
    """An entry of the Hub's device state"""
    return dict({'device': i, 'source': 'plugin', 'available': True, 'power': power, 'input': None, 'volume': volume, 'muted': muted,
                 'title': '"volume": 0.99', 'soundMode': None}, **more, commands={'volume': {'power': 'on', 'level': 0.9}}, since=1764770000, age=4)


def hub_event(plugin, name, **data):
    """An event of the Hub, as harmony-ng/docs/PLUGINS.md has it"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': name, 'data': data}).encode(), plugin.sock)
    s.close()


__all__ = ['hub_event', 'state_of', 'FakeTv', 'FakeHub', 'Remote', 'RpcError', 'wait_for', 'HOST', 'NO_METHOD', 'NOT_SUPPORTED', 'FAILED', 'REFUSED']
