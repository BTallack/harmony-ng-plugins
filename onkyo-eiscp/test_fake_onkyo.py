#!/usr/bin/env python3
"""onkyo-eiscp against a fake eISCP receiver (TCP 127.0.0.1, random port) and a fake Hub
socket (datagrams for the plugin's replies and device state reports).
Usage: test_fake_onkyo.py <bin> <work>"""
import json, os, queue, select, socket, struct, subprocess, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
os.makedirs(WORK, exist_ok=True)


def frame(msg):
    data = ('!1' + msg).encode() + b'\x1a\r\n'
    return b'ISCP' + struct.pack('>II', 16, len(data)) + bytes([1, 0, 0, 0]) + data


class FakeOnkyo:
    def __init__(self):
        self.power, self.muted, self.volume, self.selector = 1, 0, 0x38, 0x02
        self.names = {0x11: 'Apple TV', 0x23: 'SONOS & more'}
        self.audio = 'HDMI 4,Dolby D+,48 kHz,5.1 ch,Dolby D+,5.1 ch,'
        self.vmax = 100  # 200 on 0.5 dB-step models (MVL 00-C8)
        self.clients = []
        self.lock = threading.Lock()
        self.cmds = queue.Queue()
        self.queries = []
        self.mute = False  # takes the bytes, answers nothing
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.port = self.srv.getsockname()[1]
        self.srv.listen(4)
        threading.Thread(target=self._accept, daemon=True).start()

    def state_msg(self, code):
        if code == 'PWR':
            return 'PWR0%d' % self.power
        if code == 'AMT':
            return 'AMT0%d' % self.muted
        if code == 'MVL':
            return 'MVL%02X' % self.volume
        if code == 'SLI':
            return 'SLI%02X' % self.selector
        if code == 'NRI':  # its description, longer than the plugin's receive buffer
            sel = ''.join('<selector id="%02x" value="1" name="%s" zone="07" />' % (k, v.replace('&', '&amp;'))
                          for k, v in self.names.items())
            return 'NRI<?xml version="1.0" encoding="utf-8"?><response status="ok"><selectorlist>%s</selectorlist>%s</response>' % (
                sel, ''.join('<control id="Control %d" value="1" zone="1" />' % i for i in range(160)))
        if code == 'IFA':
            return 'IFA' + self.audio
        return ''

    def send(self, c, msg):
        if self.mute:
            return
        try:
            c.sendall(frame(msg))
        except OSError:
            pass

    def notify(self, code):
        m = self.state_msg(code)
        with self.lock:
            clients = list(self.clients)
        for c in clients:
            self.send(c, m)

    def _accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            with self.lock:
                self.clients.append(c)
            threading.Thread(target=self._serve, args=(c,), daemon=True).start()

    def _serve(self, c):
        buf = b''
        while True:
            try:
                d = c.recv(4096)
            except OSError:
                break
            if not d:
                break
            buf += d
            while True:
                i = buf.find(b'ISCP')
                if i < 0:
                    buf = buf[-3:]
                    break
                if i > 0:
                    buf = buf[i:]
                if len(buf) < 16:
                    break
                hdr, size = struct.unpack('>II', buf[4:12])
                if hdr < 16 or size == 0 or size > 1024:
                    buf = buf[4:]
                    continue
                if len(buf) < hdr + size:
                    break
                data, buf = buf[hdr:hdr + size], buf[hdr + size:]
                s = data.decode('latin1').lstrip('!0123456789')
                end = min([s.find(ch) for ch in ('\x1a', '\r', '\n', '\0') if s.find(ch) >= 0] or [len(s)])
                msg = s[:end]
                if len(msg) >= 3:
                    self.handle(c, msg)
        with self.lock:
            if c in self.clients:
                self.clients.remove(c)
        try:
            c.close()
        except OSError:
            pass

    def handle(self, c, msg):
        code, arg = msg[:3], msg[3:]
        if arg == 'QSTN':
            with self.lock:
                self.queries.append(code)
                send = self.state_msg(code)
            if send:
                self.send(c, send)
            return
        self.cmds.put(msg)
        with self.lock:
            if code == 'PWR' and arg in ('00', '01'):
                self.power = int(arg)
            elif code == 'AMT':
                if arg == 'TG':
                    self.muted = 1 - self.muted
                elif arg in ('00', '01'):
                    self.muted = int(arg)
            elif code == 'MVL':
                if arg == 'UP':
                    self.volume = min(self.vmax, self.volume + 1)
                elif arg == 'DOWN':
                    self.volume = max(0, self.volume - 1)
                elif len(arg) == 2 and all(ch in '0123456789abcdefABCDEF' for ch in arg):
                    self.volume = min(self.vmax, int(arg, 16))
            elif code == 'SLI':
                if len(arg) == 2 and all(ch in '0123456789abcdefABCDEF' for ch in arg):
                    self.selector = int(arg, 16)
        if code in ('PWR', 'AMT', 'MVL', 'SLI'):
            self.notify(code)

    def drop_clients(self):
        """The receiver closes every connection (as on a network glitch)."""
        with self.lock:
            clients, self.clients = list(self.clients), []
        for c in clients:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def cmd(self, timeout=2.0):
        try:
            return self.cmds.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self):
        try:
            self.srv.close()
        except OSError:
            pass


# ------------------------------------------------------------------ fake Hub socket
hub_path = os.path.join(WORK, 'hub.sock')
try:
    os.unlink(hub_path)
except OSError:
    pass
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)
reports, replies, pending_ids, cond = [], {}, set(), threading.Condition()
stop_reader = False


def hub_reader():
    while not stop_reader:
        r, _, _ = select.select([hub], [], [], 0.2)
        if not r:
            continue
        try:
            msg = json.loads(hub.recv(65536).decode())
        except (OSError, ValueError):
            continue
        with cond:
            if 'reporter' in msg:
                reports.append(msg)
            elif 'id' in msg and msg['id'] in pending_ids:
                replies[msg['id']] = msg
            cond.notify_all()


threading.Thread(target=hub_reader, daemon=True).start()


def wait_report(pred, timeout=6.0, since=0):
    end = time.time() + timeout
    with cond:
        while time.time() < end:
            for r in reports[since:]:
                if pred(r):
                    return r
            cond.wait(max(0.05, end - time.time()))
    return None


def wait_reply(rid, timeout=4.0):
    end = time.time() + timeout
    with cond:
        pending_ids.add(rid)
        while time.time() < end:
            if rid in replies:
                return replies.pop(rid)
            cond.wait(max(0.05, end - time.time()))
    return None


def state_of(report, device):
    for s in report.get('states', []):
        if s.get('device') == device:
            return s
    return None


fake = FakeOnkyo()
# an address that refuses connections immediately
tmp = socket.socket()
tmp.bind(('127.0.0.1', 0))
closed_port = tmp.getsockname()[1]
tmp.close()
# an address that never answers (a receiver in standby without Network Standby): a listener
# with a full accept queue drops every further SYN, so a connect hangs until its timeout
blackhole = socket.socket()
blackhole.bind(('127.0.0.1', 0))
blackhole.listen(0)
blackhole_port = blackhole.getsockname()[1]
blackhole_fill = []
for _ in range(2):
    c = socket.socket()
    c.setblocking(False)
    c.connect_ex(('127.0.0.1', blackhole_port))
    blackhole_fill.append(c)

# 0. every receiver offline at startup: still reported (unavailable), with no connection to wait for
offfile = os.path.join(WORK, 'devices_offline.json')
with open(offfile, 'w') as f:
    json.dump({'devices': [
        {'id': '19', 'name': 'Offline receiver', 'plugin': 'onkyo-eiscp', 'stateSource': 'plugin',
         'config': {'host': '127.0.0.1', 'port': closed_port}},
    ]}, f)
p0 = Plugin(BIN, os.path.join(WORK, 'offline'), 'onkyo-eiscp',
            env_extra={'HARMONY_HUB_SOCKET': hub_path, 'HARMONY_DEVICES_FILE': offfile})
try:
    r = wait_report(lambda r: state_of(r, '19') is not None, 5.0)
    s19 = state_of(r, '19') if r else None
    check('all receivers offline at startup: reported unavailable/unknown',
          s19 is not None and s19.get('available') is False and s19.get('power') == 'unknown')
finally:
    check('offline-only plugin stops on SIGTERM', p0.stop() == 0)
with cond:
    reports.clear()

devfile = os.path.join(WORK, 'devices.json')
with open(devfile, 'w') as f:
    json.dump({'devices': [
        {'id': '5', 'name': 'Onkyo TX-NR609', 'plugin': 'onkyo-eiscp', 'type': 'plugin:onkyo-eiscp',
         'stateSource': 'plugin',
         'config': {'host': '127.0.0.1', 'port': fake.port},
         'inputs': [{'name': 'Game', 'command': 'InputGame'}, {'name': 'TV/CD', 'command': 'InputTv/Cd'},
                    {'name': 'BD/DVD', 'command': 'InputBd/Dvd'}]},
        {'id': '9', 'name': 'Offline receiver', 'plugin': 'onkyo-eiscp', 'stateSource': 'plugin',
         'config': {'host': '127.0.0.1', 'port': closed_port}},
        {'id': '6', 'name': 'Other', 'plugin': 'samsung-tv', 'config': {'host': '127.0.0.1', 'port': 1}},
        {'id': '29', 'name': 'Silent receiver', 'plugin': 'onkyo-eiscp', 'stateSource': 'plugin',
         'config': {'host': '127.0.0.1', 'port': blackhole_port}},
        {'id': '12', 'name': 'Same receiver, no input list', 'plugin': 'onkyo-eiscp', 'stateSource': 'plugin',
         'config': {'host': '127.0.0.1', 'port': fake.port}},
        {'id': '13', 'name': 'Same receiver, renamed inputs', 'plugin': 'onkyo-eiscp', 'stateSource': 'plugin',
         'config': {'host': '127.0.0.1', 'port': fake.port},
         'inputs': [{'name': 'Movie night', 'command': 'InputStrmBox'}, {'name': 'Sonos & More'}]},
        # controlled by the plugin, its state from somewhere else (or nowhere): not reported
        {'id': '16', 'name': 'Probed receiver', 'plugin': 'onkyo-eiscp', 'stateSource': 'probe',
         'config': {'host': '127.0.0.1', 'port': closed_port}},
        {'id': '17', 'name': 'Receiver without state', 'plugin': 'onkyo-eiscp',
         'config': {'host': '127.0.0.1', 'port': closed_port}},
    ]}, f)

p = Plugin(BIN, WORK, 'onkyo-eiscp', env_extra={'HARMONY_HUB_SOCKET': hub_path, 'HARMONY_DEVICES_FILE': devfile})
cfg = {'host': '127.0.0.1', 'port': fake.port}


report_mark = 0


def send(device, command, action='tap', **kw):
    global report_mark
    with cond:
        report_mark = len(reports)
        if 'id' in kw:
            # before sending: a reply that came before wait_reply() would otherwise be dropped
            pending_ids.add(kw['id'])
    fields = dict(device_id=device, config=cfg)
    fields.update(kw)
    p.send(command, action, **fields)


def report_with(pred, timeout=6.0):
    # only reports sent after the last command: an older one with the same state (from
    # before it) would let the next command run before the plugin has seen the change
    return wait_report(pred, timeout, report_mark)


def receiver_notify(code):
    """An unsolicited change from the receiver; report_with() waits for its report."""
    global report_mark
    with cond:
        report_mark = len(reports)
    fake.notify(code)


try:
    # 1. startup: connects, queries PWR/AMT/MVL/SLI and reports the state and the offline device
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on'
                    and state_of(r, '5').get('input') == 'Game', 8.0)
    check('startup state report (power on, volume, mute, input Game)', r is not None)
    if r:
        s = state_of(r, '5')
        check('reporter/session/device ids', r.get('reporter') == 'onkyo-eiscp' and isinstance(r.get('session'), int)
              and r.get('seq', 0) >= 1 and s.get('available') is True)
        check('volume 0.56 and muted false', abs((s.get('volume') if s.get('volume') is not None else -1) - 0.56) < 1e-6
              and s.get('muted') is False)
        s9 = state_of(r, '9')
        check('unreachable receiver reported unavailable/unknown', s9 and s9.get('available') is False
              and s9.get('power') == 'unknown')
        check('device of another plugin not reported', state_of(r, '6') is None)
        check('receivers whose state source is not plugin not reported',
              state_of(r, '16') is None and state_of(r, '17') is None)
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('signal') == 'Dolby D+ 5.1')
    check('incoming signal reported from IFA', r is not None)
    check('with the listening mode and the number on the display',
          r is not None and state_of(r, '5').get('soundMode') == 'Dolby D+' and state_of(r, '5').get('volumeText') == '56')
    check('queries sent on connect', set(('PWR', 'AMT', 'MVL', 'SLI', 'IFA')).issubset(set(fake.queries)))

    # 2. discrete power with wait reply
    send('5', 'PowerOff', id='r1')
    rep = wait_reply('r1')
    check('PowerOff -> PWR00 and ok reply', rep and rep.get('ok') is True and fake.cmd() == 'PWR00')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'off')
    check('state report power off after PowerOff', r is not None)
    send('5', 'PowerOn', id='r2')
    rep = wait_reply('r2')
    check('PowerOn -> PWR01', rep and rep.get('ok') is True and fake.cmd() == 'PWR01')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on')
    check('state report power on after PowerOn', r is not None)

    # 3. toggle uses the known state
    send('5', 'PowerToggle', id='r3')
    rep = wait_reply('r3')
    check('PowerToggle on -> PWR00', rep and rep.get('ok') is True and fake.cmd() == 'PWR00')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'off')
    check('toggle power off reported', r is not None)
    send('5', 'PowerToggle', id='r4')
    rep = wait_reply('r4')
    check('PowerToggle off -> PWR01', rep and rep.get('ok') is True and fake.cmd() == 'PWR01')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on')
    check('toggle power on reported', r is not None)
    # two toggles in a row, the second before the receiver's answer: off, then on again
    send('5', 'PowerToggle')
    send('5', 'PowerToggle')
    check('two quick PowerToggles -> PWR00 then PWR01', [fake.cmd(), fake.cmd()] == ['PWR00', 'PWR01'])
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('power') == 'on', 4.0)
    check('power on reported after two quick toggles', r is not None and fake.power == 1)

    # 4. held volume: once per press and each repeat, nothing on release
    for a in ('press', 'repeat', 'repeat', 'release'):
        send('5', 'VolumeUp', a)
    check('held VolumeUp -> 3 x MVLUP', [fake.cmd() for _ in range(3)] == ['MVLUP', 'MVLUP', 'MVLUP']
          and fake.cmd(0.5) is None)
    send('5', 'VolumeDown')
    check('VolumeDown tap -> MVLDOWN', fake.cmd() == 'MVLDOWN')

    # 5. absolute volume uses the value and the hex scale
    send('5', 'Volume', value=42, id='r5')
    rep = wait_reply('r5')
    check('Volume 42 -> MVL2A', rep and rep.get('ok') is True and fake.cmd() == 'MVL2A')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('volume') is not None
                    and abs(state_of(r, '5')['volume'] - 0.42) < 1e-6)
    check('state report volume 0.42', r is not None)

    # 6. mute
    send('5', 'MuteOn', id='r6')
    rep = wait_reply('r6')
    check('MuteOn -> AMT01', rep and rep.get('ok') is True and fake.cmd() == 'AMT01')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('muted') is True)
    check('state report muted true', r is not None)
    send('5', 'MuteOff')
    check('MuteOff -> AMT00', fake.cmd() == 'AMT00')
    send('5', 'MuteToggle')
    check('MuteToggle -> AMTTG', fake.cmd() == 'AMTTG')
    # the AudioMuting* names (stock Onkyo commands) also ask for the mute state afterwards;
    # a poll asks for PWR as well, so only more AMT than PWR questions count
    for c, m in (('AudioMutingOn', 'AMT01'), ('AudioMutingOff', 'AMT00'), ('AudioMutingToggle', 'AMTTG')):
        with fake.lock:
            nq = len(fake.queries)
        send('5', c)
        sent = fake.cmd()
        asked = False
        end = time.time() + 2.0
        while not asked and time.time() < end:
            with fake.lock:
                new = fake.queries[nq:]
            asked = new.count('AMT') > new.count('PWR')
            time.sleep(0.05)
        check('%s -> %s, then AMTQSTN' % (c, m), sent == m and asked)

    # 7. inputs: the stock names and the configured input spelling in state
    send('5', 'InputTv/Cd', id='r7')
    rep = wait_reply('r7')
    check('InputTv/Cd -> SLI23', rep and rep.get('ok') is True and fake.cmd() == 'SLI23')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('input') == 'TV/CD')
    check('state report input TV/CD', r is not None)
    send('5', 'InputBd/Dvd')
    check('InputBd/Dvd -> SLI10', fake.cmd() == 'SLI10')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('input') == 'BD/DVD')
    check('state report input BD/DVD', r is not None)

    # 8. unsolicited change from the receiver (front panel / its own remote)
    fake.selector = 0x02
    receiver_notify('SLI')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('input') == 'Game')
    check('notification from the receiver updates the reported input', r is not None)
    # the receiver's own input names: reported as they are without an input list; with one, the entry
    # whose command selects the input, or that has the receiver's name
    for code, bare, listed in ((0x11, 'Apple TV', 'Movie night'), (0x23, 'SONOS & more', 'Sonos & More'),
                               (0x02, 'Game', None)):
        fake.selector = code
        receiver_notify('SLI')
        r = report_with(lambda r: state_of(r, '12') and state_of(r, '12').get('input') == bare
                        and state_of(r, '13').get('input') == listed)
        check('input %02X is %s without a list, %s with one' % (code, bare, listed), r is not None)
    # the receiver tells no new format: the plugin asks for it when the input changes
    fake.audio = 'OPTICAL 1,PCM,48 kHz,2.0 ch,Stereo,2.1 ch,'
    fake.selector = 0x10
    receiver_notify('SLI')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('signal') == 'PCM 2.0', 6.0)
    check('a new input gives its signal', r is not None)
    # an input the device's list does not have is left out of the report
    fake.selector = 0x2B
    receiver_notify('SLI')
    r = report_with(lambda r: state_of(r, '5') and 'input' not in state_of(r, '5'))
    check('input not in the device inputs is omitted', r is not None)
    fake.selector = 0x02
    receiver_notify('SLI')

    # 9. a 0.5 dB-step model (MVL 00-C8): reported on 0-200, Volume reaches the whole range
    with fake.lock:
        fake.vmax, fake.volume = 200, 0x90
    receiver_notify('MVL')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('volume') is not None
                    and abs(state_of(r, '5')['volume'] - 0.72) < 1e-6)
    check('MVL90 on a 0.5 dB-step model reported as 0.72', r is not None)
    send('5', 'Volume', value=100, id='r5b')
    rep = wait_reply('r5b')
    check('Volume 100 -> MVLC8 on a 0.5 dB-step model', rep and rep.get('ok') is True and fake.cmd() == 'MVLC8')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('volume') == 1)
    check('state report volume 1.0 at MVLC8', r is not None)
    send('5', 'Volume', value=42)
    check('Volume 42 -> MVL54 on a 0.5 dB-step model', fake.cmd() == 'MVL54')

    # 10. a receiver that never answers delays no other: its connection does not block the loop
    send('29', 'PowerOn', id='r20', config={'host': '127.0.0.1', 'port': blackhole_port})
    t0 = time.time()
    send('5', 'MuteOff', id='r21')
    rep = wait_reply('r21')
    dt = time.time() - t0
    check('command to a live receiver answered at once while another one is connecting (%.2f s)' % dt,
          rep and rep.get('ok') is True and dt < 0.5 and fake.cmd() == 'AMT00')
    rep = wait_reply('r20', 4.0)
    check('command to the silent receiver refused when its connection times out',
          rep and rep.get('ok') is False and time.time() - t0 >= 1.0)
    worst = 0.0
    for i in range(8):
        t1 = time.time()
        send('5', 'MuteOff', id='r3%d' % i)
        rep = wait_reply('r3%d' % i)
        worst = max(worst, time.time() - t1 if rep else 9.0)
        fake.cmd(0.5)
        time.sleep(0.4)
    check('replies stay prompt while the silent receiver is retried (worst %.2f s)' % worst, worst < 0.5)
    r = wait_report(lambda r: state_of(r, '29') and state_of(r, '29').get('available') is False)
    check('silent receiver reported unavailable', r is not None)

    # 10b. a burst of commands from the Hub: every one answered at once
    t1 = time.time()
    for i in range(12):
        send('5', 'MuteOff', id='rb%d' % i)
    reps = [wait_reply('rb%d' % i) for i in range(12)]
    dt = time.time() - t1
    check('burst of 12 commands all answered (%.2f s)' % dt,
          all(r and r.get('ok') is True for r in reps) and dt < 1.0)
    for _ in range(12):
        fake.cmd(0.5)

    # 11. a command while the connection is down waits for it, then runs
    fake.drop_clients()
    time.sleep(0.3)
    send('5', 'MuteOn', id='r40')
    rep = wait_reply('r40', 4.0)
    check('command after a dropped connection reconnects and runs', rep and rep.get('ok') is True
          and fake.cmd() == 'AMT01')

    # 12. raw eISCP message, unknown command, unreachable device
    send('5', 'eiscp:LMD0B', id='r8')
    rep = wait_reply('r8')
    check('raw eiscp:LMD0B sent', rep and rep.get('ok') is True and fake.cmd() == 'LMD0B')
    # menu keys and listening modes: once per button, only the arrows repeat while held
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'manifest.json')) as f:
        dd = json.load(f)['device_definition']
    names = [c['name'] for c in dd['default_commands'] + dd['optional_commands']]
    extra = names[names.index('Setup'):names.index('ModeAllChStereo') + 1] + names[names.index('Menu'):]
    codes = {}
    for n, c in enumerate(extra):
        send('5', c, id='m%d' % n)
        rep = wait_reply('m%d' % n)
        codes[c] = fake.cmd() if rep and rep.get('ok') is True else None
    check('every menu key and listening mode of the manifest is sent', len(extra) == 35
          and all(m and m[:3] in ('OSD', 'LMD') for m in codes.values()))
    check('the menu keys', [codes[c] for c in ('Setup', 'QuickMenu', 'DirectionUp', 'DirectionLeft', 'Enter', 'Return')]
          == ['OSDMENU', 'OSDQUICK', 'OSDUP', 'OSDLEFT', 'OSDENTER', 'OSDEXIT'])
    check('the listening modes', [codes[c] for c in ('ListenModeUp', 'ModeMovie', 'ModeStereo', 'ListenModeStraight')]
          == ['LMDUP', 'LMDMOVIE', 'LMD00', 'LMD40'])
    for c, want in (('DirectionDown', ['OSDDOWN'] * 3), ('Enter', ['OSDENTER']), ('ListenModeUp', ['LMDUP'])):
        for a in ('press', 'repeat', 'repeat', 'release'):
            send('5', c, a)
        check('held %s -> %d x %s' % (c, len(want), want[0]), [fake.cmd() for _ in want] == want and fake.cmd(0.5) is None)
    send('5', 'DirectionDown', 'repeat', ts=1)
    check('an arrow repeat that waited too long is dropped', fake.cmd(0.5) is None)
    send('5', 'Nope', id='r9')
    rep = wait_reply('r9')
    check('unknown command refused', rep and rep.get('ok') is False and rep.get('reason') == 'unknown command')
    send('9', 'PowerOn', id='r10', config={'host': '127.0.0.1', 'port': closed_port})
    rep = wait_reply('r10')
    check('unreachable receiver answered with a refusal', rep and rep.get('ok') is False)

    # 13. events of the Hub: a command that did not go through the plugin
    def event(name, **data):
        global report_mark
        with cond:
            report_mark = len(reports)
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
            s.sendto(json.dumps({'event': name, 'data': data}).encode(), p.sock)

    def reports_done(quiet=1.5, timeout=10.0):
        end = time.time() + timeout
        with cond:
            n, since = len(reports), time.time()
            while time.time() < end and time.time() - since < quiet:
                cond.wait(0.1)
                if len(reports) != n:
                    n, since = len(reports), time.time()

    reports_done()  # those of the commands above
    with fake.lock:
        del fake.queries[:]
    event('command_sent', device='5', command='PowerOn', power='on', transport='ir')
    t0 = time.time()
    r = report_with(lambda r: state_of(r, '5'), 6.0)
    dt = time.time() - t0
    check('an unchanged state is reported once after an infrared power command (%.1f s)' % dt,
          r is not None and state_of(r, '5').get('power') == 'on' and dt < 4.5)
    with fake.lock:
        asked = fake.queries.count('PWR')
    check('and was asked before', asked >= 1)
    check('no command went to the receiver', fake.cmd(0.3) is None)
    # the receiver leaves without a word: its connection is not kept for 40 s
    fake.mute = True
    event('command_sent', device='5', command='PowerOff', power='off', transport='ir')
    r = report_with(lambda r: state_of(r, '5') and state_of(r, '5').get('available') is False, 9.0)
    check('a receiver that does not answer after a power off is unavailable within seconds', r is not None)
    with cond:
        old = [s for s in (state_of(x, '5') for x in reports[report_mark:]) if s and s.get('available') is not False]
    check('and its state from before the command is not reported meanwhile', not old)
    # commands that go on do not put that off
    fake.mute = False
    check('it is back', report_with(lambda r: (state_of(r, '5') or {}).get('available') is True, 40.0) is not None)
    reports_done()
    fake.mute = True
    event('command_sent', device='5', command='PowerOff', power='off', transport='ir')
    mark, t0, gone = report_mark, time.time(), None
    while time.time() - t0 < 12 and gone is None:
        time.sleep(1.5)
        event('command_sent', device='5', command='PowerOff', power='off', transport='ir')
        with cond:
            if any((state_of(x, '5') or {}).get('available') is False for x in reports[mark:]):
                gone = time.time() - t0
    check('nor do further commands put it off (%s s)' % (gone and round(gone, 1)), gone is not None and gone < 8)
    fake.mute = False
    # off the network for long: the retry interval has grown, a command makes it short again
    late = socket.socket()
    late.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    late.bind(('127.0.0.1', closed_port))
    late.listen(4)
    late.settimeout(5)
    event('command_sent', device='9', command='PowerOn', power='on', transport='ir')
    try:
        late.accept()[0].close()
        came = True
    except OSError:
        came = False
    late.close()
    check('a receiver that was off for long is connected within seconds after its power on', came)
    with open(devfile) as f:
        devs = json.load(f)
    devs['devices'].append({'id': '21', 'plugin': 'onkyo-eiscp', 'stateSource': 'plugin',
                            'config': {'host': '127.0.0.1', 'port': closed_port}})
    with open(devfile + '.new', 'w') as f:
        json.dump(devs, f)
    os.rename(devfile + '.new', devfile)
    event('config_changed', files=['devices'])
    check('a changed device list is read at once', report_with(lambda r: state_of(r, '21'), 5.0) is not None)

    # reports are ordered and sane
    with cond:
        seqs = [r.get('seq') for r in reports if r.get('reporter') == 'onkyo-eiscp']
    check('state reports have increasing seq', len(seqs) >= 3 and all(b > a for a, b in zip(seqs, seqs[1:])))
finally:
    rc = p.stop()
stop_reader = True
fake.close()
for c in blackhole_fill + [blackhole]:
    c.close()
try:
    hub.close()
except OSError:
    pass
check('stops on SIGTERM', rc == 0)
print('onkyo-eiscp: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
