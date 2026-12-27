#!/usr/bin/env python3
"""samsung-soundbar against a fake soundbar with IP Control (2024 and later models).
Usage: test_ip_control.py <binary> <work dir>. Built with short times, see scripts/run_host_tests.sh."""
import http.server, json, os, stat, sys, threading, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.join(HERE, '..', 'scripts'), os.path.join(HERE, '..', 'samsung-tv')]
from fake_tv import FakeHub, hub_event, Remote, RpcError, wait_for  # noqa: E402
from fake_ipc import FakeIpc  # noqa: E402
from fake_upnp import FakeUpnp  # noqa: E402
from fake_wam import FakeWam  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = os.path.abspath(sys.argv[1]), '.'  # relative: a socket's path has 107 characters at most
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])
HOST = '127.0.0.1'
NO_METHOD, PARAMS = -32601, -32602


class Bar:
    """IP Control as documented for the HW-Q990F and HW-Q990D"""

    def __init__(self):
        self.power, self.volume, self.mute, self.input, self.sound, self.woofer = True, 11, False, 'E_ARC', 'STANDARD', 0
        self.no, self.deaf = set(), set()       # methods it does not have; sound modes it accepts and ignores
        self.arc = 'E_ARC'                      # what "ARC" becomes
        self.earc = True                        # it takes E_ARC
        self.lost = 0                           # so many key presses get lost
        self.late = 0                           # a new input shows after this time
        self.ipc = FakeIpc(1516, WORK, on_call=self.call)
        self.ipc.bad_token, self.ipc.gap = 'http', 4

    def call(self, m, p):
        if m in self.no:
            raise RpcError(NO_METHOD)
        if m == 'powerControl':
            if p:
                self.power = {'powerOn': True, 'powerOff': False}[p['power']]
            return {'power': 'powerOn' if self.power else 'powerOff'}
        if m == 'getVolume':
            return {'volume': self.volume}
        if m == 'getMute':
            return {'mute': self.mute}
        if m == 'volumeControl':
            if type(p['volume']) is not int:
                raise RpcError(PARAMS)
            self.volume = p['volume']
            return {'success': True}
        if m == 'muteControl':
            if type(p['mute']) is not bool:
                raise RpcError(PARAMS)
            self.mute = p['mute']
            return {'success': True}
        if m == 'inputSelectControl':
            v = p.get('inputSource')
            if v in ('HDMI_IN1', 'BT', 'WIFI_IDLE', 'ARC') or (v == 'E_ARC' and self.earc):
                new = self.arc if v == 'ARC' else v
                if self.late:
                    threading.Timer(self.late, lambda: setattr(self, 'input', new)).start()
                else:
                    self.input = new
            elif v:
                return {'success': False}
            return {'inputSource': self.input}
        if m == 'soundModeControl':
            if p and p['soundMode'] not in self.deaf:
                self.sound = p['soundMode']
            return {'success': True} if p else {'soundMode': self.sound}
        if m == 'remoteKeyControl':
            k = p['remoteKey']
            if self.lost:
                self.lost -= 1
            elif k in ('VOL_UP', 'VOL_DOWN'):
                self.volume += 1 if k == 'VOL_UP' else -1
            elif k == 'MUTE':
                self.mute = not self.mute
            else:
                self.woofer += 1 if k == 'WOOFER_PLUS' else -1
            return {'success': True}
        if m == 'getIdentifier':
            return {'identifier': '22_AV_HW-Q990F'}
        raise RpcError(NO_METHOD)


class Page:
    """http://<host>:8001/api/v2/"""

    def __init__(self, kind='Samsung Speaker', model='HW-Q990F'):
        page = self
        self.asked, self.slow = 0, 0
        self.body = {'device': {'type': kind, 'modelName': model}}

        class H(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                page.asked += 1
                time.sleep(page.slow)
                self.send_response(200)
                self.end_headers()
                try:
                    self.wfile.write(json.dumps(page.body).encode())
                except OSError:  # the plugin did not wait for it
                    pass

            def log_message(self, *a):
                pass
        self.srv = http.server.ThreadingHTTPServer((HOST, 8001), H)
        threading.Thread(target=self.srv.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()

    def stop(self):
        self.srv.shutdown()
        self.srv.server_close()


hub = FakeHub(WORK)
bar = Bar()


def start(name, *devices):
    global p, send, began
    began = time.time()
    hub.devices[:] = devices
    hub.reports.clear()
    p = Plugin(BIN, os.path.join(WORK, name), 'samsung-soundbar', {'HARMONY_HUB_SOCKET': hub.path})
    send = Remote(p, hub)
    send.cfg = {'host': HOST}


def cpu():
    """Processor time of the plugin so far, in seconds"""
    f = open('/proc/%d/stat' % p.proc.pid).read().rsplit(')', 1)[1].split()
    return (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')


def stop():
    c = cpu() / (time.time() - began)
    check('no busy loop (%d %% of the time)' % (100 * c), c < 0.4)
    check('stops on SIGTERM', p.stop() == 0)
    log = open(p.log_path).read()
    check('no address in the log', '127.0.0.' not in log and '.test' not in log)
    check('no token or MAC address in the log', 'TOKEN' not in log and 'AA:BB' not in log)


def caps():
    try:
        return open(os.path.join(p.data, 'caps-' + HOST)).read()
    except OSError:
        return ''


def says(r, *words):
    return isinstance(r, str) and all(w in r for w in words)


def pair(timeout=25, **config):
    p.clear_status()
    p.send('pair', 'start_pair', timeout_s=30, **config)
    return p.status(timeout) or {'ok': None, 'message': ''}


def now(wait=5, **want):
    return wait_for(lambda: hub.reports and all(hub.reports[-1][1].get('1', {}).get(k) == v for k, v in want.items()), wait)


asked = lambda since=0: bar.ipc.methods(since).count('createAccessToken')
dev = {'id': '1', 'plugin': 'samsung-soundbar', 'stateSource': 'plugin', 'config': {'host': HOST}, 'commands': []}


def commands():
    page = Page()
    start('c')
    st = pair(host=HOST)
    check('found and checked', st['ok'] and all(w in st['message'] for w in ('HW-Q990F', 'power', 'volume', 'inputs', 'sound modes', 'every few seconds')))
    check('one token, nothing set', asked() == 1 and bar.ipc.sets() == [])
    path = os.path.join(p.data, 'ipc-token-' + HOST)
    check('the token is readable only by the plugin', stat.S_IMODE(os.stat(path).st_mode) == 0o600)
    check('stored', 'ipc 1516' in caps() and 'ipc.sound r' in caps() and 'wam 0' in caps())
    t = time.time()
    check('Volume, as a number', send('Volume', value=20) is True and bar.volume == 20 and bar.ipc.sets(t) == [('volumeControl', {'volume': 20})])
    check('VolumeUp, VolumeDown', send('VolumeUp') is True and bar.volume == 21 and send('VolumeDown') is True and bar.volume == 20)
    bar.ipc.delay = 0.12
    send('VolumeUp', 'press')
    for _ in range(9):
        p.send('VolumeUp', 'repeat', config=send.cfg)
        time.sleep(0.1)
    check('held: the steps add up', wait_for(lambda: bar.volume == 39, 3))
    bar.ipc.delay = 0
    check('MuteOn, MuteToggle', send('MuteOn') is True and bar.mute and send('MuteToggle') is True and not bar.mute)
    check('InputHDMI1', send('InputHDMI1') is True and bar.input == 'HDMI_IN1')
    bar.late = 0.6
    check('InputBluetooth, a slow change', send('InputBluetooth') is True and bar.input == 'BT')
    bar.late = 0
    check('InputTV: E_ARC', send('InputTV') is True and bar.input == 'E_ARC')
    check('an input it refuses: said, and stored', says(send('InputHDMI2'), 'does not have this input') and 'ip:HDMI_IN2' in caps())
    t = time.time()
    check('refused at once', says(send('InputHDMI2'), 'does not have this input') and not bar.ipc.methods(t))
    check('InputUSB: no such value', says(send('InputUSB'), 'does not have this input'))
    check('SoundGame', send('SoundGame') is True and bar.sound == 'GAME')
    bar.deaf = {'MUSIC'}
    r = send('SoundMusic')
    check('"success" without a change: said (%.1f s)' % send.took, says(r, 'does not have this sound mode') and send.took < 4)
    check('only this one', send('SoundAdaptive') is True and bar.sound == 'ADAPTIVE' and 'ipc.sound rs' in caps())
    check('sound:SURROUND', send('sound:SURROUND') is True and bar.sound == 'SURROUND')
    check('WooferUp, WooferDown: keys', send('WooferUp') is True and bar.woofer == 1 and send('WooferDown') is True and bar.woofer == 0)
    check('BassUp, EQPop, SleepTimer, Play: not there', all(says(r, 'does not have this function') for r in (
        send('BassUp'), send('EQPop'), send('SleepTimer', value=10), send('Play'))))
    check('ip:', send('ip:soundModeControl soundMode=GAME') is True and bar.sound == 'GAME' and send('ip:volumeControl volume=15') is True and bar.volume == 15)
    check('ip: a method it does not have', says(send('ip:getCodec2'), 'does not have this function'))
    n = asked()
    check('ip:createAccessToken: refused', says(send('ip:createAccessToken'), 'by itself') and asked() == n)
    check('PowerOff, PowerOff, PowerToggle, PowerOn', send('PowerOff') is True and not bar.power and send('PowerOff') is True
          and send('PowerToggle') is True and bar.power and send('PowerOn') is True)
    check('never two requests at once', bar.ipc.most == 1)

    # no volumeControl and muteControl: the keys of the remote
    bar.no = {'volumeControl', 'muteControl'}
    bar.volume = 10
    check('VolumeUp by key', send('VolumeUp') is True and bar.volume == 11 and 'ipc.volume rx' in caps())
    bar.lost = 1
    check('a lost press is made up for', send('Volume', value=16) is True and bar.volume == 16)
    t = time.time()
    check('MuteOn by key', send('MuteOn') is True and bar.mute)
    t = time.time()
    check('MuteOn again: no key, it only toggles', send('MuteOn') is True and bar.mute and 'remoteKeyControl' not in bar.ipc.methods(t))
    check('MuteToggle, MuteOff', send('MuteToggle') is True and not bar.mute and send('MuteOff') is True and not bar.mute)
    bar.volume = 20
    send('VolumeDown', 'press')
    for _ in range(4):
        p.send('VolumeDown', 'repeat', config=send.cfg)
        time.sleep(0.1)
    check('held: one key for each repeat', wait_for(lambda: bar.volume == 15, 3) and not wait_for(lambda: bar.volume != 15, 0.5))
    bar.no.add('remoteKeyControl')
    check('no keys either: said', says(send('VolumeUp'), 'does not have this function'))

    class Dev: volume, mute = 5, False
    d = Dev()
    upnp = FakeUpnp(d)
    check('with UPnP: that', pair(host=HOST)['ok'] and send('Volume', value=9) is True and d.volume == 9 and send('MuteOn') is True and d.mute)
    upnp.stop()
    bar.no = set()

    # ARC where there is no eARC
    bar.earc, bar.arc, bar.input = False, 'ARC', 'BT'
    check('InputTV: E_ARC, then ARC', pair(host=HOST)['ok'] and send('InputTV') is True and bar.input == 'ARC')
    bar.earc, bar.arc = True, 'E_ARC'
    page.stop()
    check('InputTVSpeakers: only the older API has it', says(send('InputTVSpeakers'), 'does not have') and not [q for q in bar.ipc.sets() if 'avsource' in str(q)])
    stop()


def state():
    page = Page()
    bar.power, bar.volume, bar.mute, bar.input = True, 11, False, 'E_ARC'
    bar.ipc.tokens.clear()
    bar.ipc.asked = 0
    start('s', dev)
    check('all of it, with a token of its own', now(power='on', volume=0.11, muted=False, input='InputTV', available=True, wait=8))
    bar.volume, bar.input = 30, 'HDMI_IN1'
    check('changes made elsewhere', now(volume=0.3, input='InputHDMI1', wait=4))
    bar.power = False
    check('off', now(power='off', input=None))
    time.sleep(0.5)
    t = time.time()
    time.sleep(1.5)
    check('off: read rarely, and only the power', set(bar.ipc.methods(t)) <= {'powerControl'} and len(bar.ipc.methods(t)) <= 2)
    check('PowerOn', send('PowerOn') is True and now(power='on', volume=0.3))
    # the token
    for kind in ('top', 'http'):
        time.sleep(1.2)
        bar.ipc.bad_token, bar.ipc.gap = kind, 0
        bar.ipc.tokens.clear()
        n = asked()
        check('rejected token (%s): a new one, and the command once more' % kind, send('Volume', value=25) is True and bar.volume == 25 and asked() == n + 1)
        bar.volume = 1
    # HTTP 400 while another client asks
    old, once = bar.ipc._answer, [1]

    def crowded(s, q, token, params):
        if once and q['method'] == 'volumeControl':
            once.pop()
            s.sendall(b'HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n')
            return False
        return old(s, q, token, params)
    bar.ipc._answer, n = crowded, asked()
    check('HTTP 400 once: the token stays', send('Volume', value=26) is True and bar.volume == 26 and not once and asked() == n)
    bar.ipc._answer = old
    # in standby it closes its port
    bar.ipc.stop()
    check('closed port: off', now(power='off', available=True, wait=4))
    check('PowerOff: ok, it is off', send('PowerOff') is True)
    check('InputTV: said', says(send('InputTV'), 'does not answer'))
    send.cfg['mac'] = 'AA:BB:CC:00:11:33'
    check('PowerOn: Wake-on-LAN', send('PowerOn') is True and 'Wake-on-LAN sent' in open(p.log_path).read())
    bar.power = False
    bar.ipc.start()
    check('it answers in standby: switched on', wait_for(lambda: bar.power, 7) and now(power='on'))
    # another app takes tokens too: each new one ends ours
    time.sleep(1.2)
    n = asked()
    real, bar.ipc.tokens = bar.ipc.tokens, set()

    class Never(set):
        def add(self, x):
            pass
    bar.ipc.tokens = Never()
    check('power unknown while it does not let us in', now(power='unknown', available=True, wait=4))
    time.sleep(3)
    m = asked()
    time.sleep(2)
    check('after three rejections it rests (%d requests for a token)' % (m - n), m - n <= 3 and asked() == m)
    check('a command then: said', says(send('MuteOn'), 'another app'))
    bar.ipc.tokens = real
    check('Find and check begins again', pair(host=HOST)['ok'] and send('MuteOn') is True)
    bar.mute = False
    # the token cannot be written
    path = os.path.join(p.data, 'ipc-token-' + HOST)
    time.sleep(1.2)
    n = asked()
    os.unlink(path)
    os.mkdir(path)
    check('a token that cannot be saved works too', wait_for(lambda: asked() == n + 1, 4) and send('Volume', value=27) is True and bar.volume == 27)
    time.sleep(3)
    check('and is asked for once', asked() == n + 1)
    os.rmdir(path)
    # only one token is valid, and another app takes one all the time
    check('checked', pair(host=HOST)['ok'])
    n = asked()
    for _ in range(9):
        bar.ipc.tokens.clear()
        time.sleep(1.3)
    check('not more than three tokens are taken then (%d)' % (asked() - n), 1 <= asked() - n <= 3)
    check('Find and check begins again', pair(host=HOST)['ok'] and send('MuteOn') is True)
    bar.mute = False
    # another key
    bar.ipc.start('other')
    r = send('MuteOn')
    check('another key: refused', says(r, 'another key') and not bar.mute)
    check('until the user checks it', pair(host=HOST)['ok'] and send('MuteOn') is True and bar.mute)
    page.stop()
    stop()


def firmware():
    """New firmware: it is checked again. Without WAM the version is on the information page."""
    page = Page()
    fw = page.body['device']
    fw['firmwareVersion'] = 'HW-Q990FWWB-1010.5'
    bar.ipc.start()       # with its first key again
    bar.ipc.asked = 0
    bar.power, bar.no = True, {'soundModeControl'}
    checks = lambda: open(p.log_path).read().count(' found, IP Control')
    away = lambda: (bar.ipc.stop(), now(power='off', wait=4), bar.ipc.start(), now(power='on', wait=6))[3]
    start('v', dev)
    check('the version is stored', now(power='on', wait=8) and wait_for(lambda: 'version HW-Q990FWWB-1010.5' in caps() and 'ipc.sound n' in caps(), 5))
    n, c = page.asked, checks()
    time.sleep(2.5)
    check('the page is not read again and again', page.asked - n <= 1 and checks() == c)
    n = page.asked
    check('away and back: read once, no new check', away() and wait_for(lambda: page.asked == n + 1, 3) and not wait_for(lambda: checks() > c, 1.5))
    fw['firmwareVersion'], bar.no = 'HW-Q990FWWB-1020.1', set()
    check('new firmware: checked again', away() and wait_for(lambda: '1020.1' in caps() and 'ipc.sound r' in caps(), 6) and checks() == c + 1)
    check('its new function works', send('SoundGame') is True and bar.sound == 'GAME')
    # no version, or no page at all
    for v in ('Unknown', None):
        c, n = checks(), page.asked
        fw.pop('firmwareVersion', None) if v is None else fw.update(firmwareVersion=v)
        check('version %s: nothing happens' % v, away() and wait_for(lambda: page.asked > n, 3) and not wait_for(lambda: checks() > c, 1.5) and '1020.1' in caps())
    # a page that takes its time
    page.slow, n = 1.8, page.asked
    check('a command does not wait for a slow page', away() and wait_for(lambda: page.asked > n, 3) and send('Volume', value=33) is True and bar.volume == 33 and send.took < 1)
    page.slow = 0
    page.stop()
    back = away()
    hub.reports.clear()
    time.sleep(2)
    check('no page: the soundbar stays on', back and send('Volume', value=22) is True and now(volume=0.22) and all(r[1]['1']['power'] == 'on' for r in hub.reports))
    page = Page()
    page.body['device']['firmwareVersion'] = 'HW-Q990FWWB-1030.0'
    stop()
    start('v', dev)
    check('new firmware while the plugin did not run', wait_for(lambda: '1030.0' in caps() and checks() == 1, 8))
    page.stop()
    stop()


def finding():
    # IP control is off
    page = Page()
    bar.ipc.allow, bar.ipc.asked = 'off', 0
    start('f')
    st = pair(host=HOST)
    check('IP control off: how to turn it on', not st['ok'] and 'SmartThings' in st['message'])

    class Dev: volume, mute = 5, False
    upnp = FakeUpnp(Dev())
    time.sleep(5)
    st = pair(host=HOST)
    check('with UPnP as well', st['ok'] and 'Only volume and mute work now' in st['message'] and 'SmartThings' in st['message'])
    check('a command that needs it', says(send('InputTV'), 'SmartThings') and send('Volume', value=8) is True)
    upnp.stop()
    bar.ipc.allow = 'yes'
    page.stop()
    # a TV has IP Control too, and asks on its screen for each token
    page = Page('Samsung SmartTV', 'QE65Q90R')
    n = asked()
    st = pair(host=HOST)
    check('a TV: said, and no question on its screen', not st['ok'] and 'Smart TV plugin' in st['message'] and asked() == n)
    page.stop()
    stop()
    start('f2')
    page = Page('Samsung SmartTV', 'QE65Q90R')
    n = asked()
    check('a command for a TV: the same', says(send('VolumeUp'), 'Smart TV plugin') and asked() == n)
    page.stop()
    stop()
    start('f3')
    n = asked()
    check('nobody says what it is: no request for a token', says(send('PowerOn'), 'MAC address') and asked() == n)
    bar.ipc.asked = 0
    check('only after Find and check', pair(host=HOST)['ok'] and asked() == n + 1 and send('InputTV') is True)
    stop()
    # both
    page = Page()
    wam = FakeWam()
    bar.ipc.asked = 0
    bar.ipc.gap = 0.9     # the pause of this build is 1 s; the second request comes right after the first
    start('f4', dev)
    st = pair(host=HOST)
    check('WAM and IP Control together', st['ok'] and 'equalizer' in st['message'] and 'sound modes' in st['message'])
    t = time.time()
    check('volume over WAM, sound mode over IP Control', send('Volume', value=33) is True and wam.volume == 33
          and send('SoundSurround') is True and bar.sound == 'SURROUND' and bar.ipc.sets(t) == [('soundModeControl', {'soundMode': 'SURROUND'})])
    t = time.time()
    time.sleep(2)
    check('the state comes over WAM only', now(volume=0.33) and not bar.ipc.methods(t))
    wam.stop()
    page.stop()
    stop()


def events():
    page = Page()
    start('e', dev)
    check('on', now(power='on', input='InputTV', wait=8))
    ev = lambda **d: hub_event(p, 'command_sent', transport='ir', action='tap', **d)
    tv = lambda power, **d: hub_event(p, 'device_state', type='device_state', seq=1, ts=1, devices=[dict({'device': '3', 'linkedTo': ['1'], 'available': True, 'power': power}, **d)])
    t = time.time()
    tv('on')
    time.sleep(0.5)
    bar.power = False
    tv('off')
    check('the linked TV went off: the soundbar too', now(power='off', wait=2))
    time.sleep(1.5)
    at = time.time()
    time.sleep(2)
    check('that ends it: no more requests', not bar.ipc.methods(at))
    bar.power, bar.volume = True, 22
    tv('off', input='HDMI 1')
    time.sleep(1.5)
    check('another change of the TV: nothing is read', not bar.ipc.methods(at))
    tv('on', linkedTo=['11', '4'])
    ev(device='3', command='PowerOn', power='on', linkedTo=['11'])
    ev(device='9', command='PowerOn', power='on')
    time.sleep(1.5)
    check('devices that are not linked: nothing', not bar.ipc.methods(at))
    ev(device='3', command='PowerOn', power='on', linkedTo=['1'])
    check('infrared to the linked TV: read', now(power='on', volume=0.22, wait=2))
    time.sleep(1)
    n, at = len(hub.reports), time.time()
    ev(device='1', command='PowerOff', power='off')
    time.sleep(3.6)
    got = [round(x - at, 1) for x, _ in hub.reports[n:]]
    check('PowerOff that did nothing: "on" once more, after 2 to 3 s %s' % got, len(got) == 1 and 2 <= got[0] <= 3.2)
    bar.volume = 23
    ev(device='1', command='VolumeUp')
    check('volume by infrared', now(volume=0.23, wait=2))
    check('it only reads', not bar.ipc.sets(t))
    n = hub.asked
    hub_event(p, 'config_changed', type='config_changed', files=['settings'])
    time.sleep(0.5)
    check('another file changed: the devices are not read', hub.asked == n)
    hub.devices[:] = []
    hub_event(p, 'config_changed', type='config_changed', files=['settings', 'devices'])
    check('the devices changed: read', wait_for(lambda: hub.asked == n + 1 and hub.reports[-1][1] == {}, 2))
    page.stop()
    stop()


p = None
PART = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PART', '')
try:
    for name, part in (('commands', commands), ('state', state), ('finding', finding), ('firmware', firmware), ('events', events)):
        if PART == name or (not PART and part != events):  # events: built with the real times
            part()
finally:
    if p and p.proc.poll() is None:
        p.stop()
if failures and hub.reports:
    print(hub.reports[-1][1])
print('samsung-soundbar IP Control%s: %s' % (' ' + PART if PART else '', 'all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
