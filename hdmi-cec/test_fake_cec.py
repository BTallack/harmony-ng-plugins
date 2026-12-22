#!/usr/bin/env python3
"""hdmi-cec against a fake HDMI-CEC bus that behaves like the one it was written on: an LG TV that
stops answering in deep standby, a Denon receiver that ignores a quick volume tap, reports a step
late (each further press is another step) and wakes the TV,
an Apple TV, and an Xbox that takes no part in CEC (its input is still switched to).

Usage: test_fake_cec.py <hdmi_cec binary built with -DHUB_API_PORT=18091> <work dir>
"""
import http.server
import json
import os
import socket
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

API_PORT = 18091
PID = 'hdmi-cec'


class Bus:
    """The devices by logical address, and every message the plugin sent"""

    def __init__(self):
        self.lock = threading.Lock()
        self.dev = {
            0: {'pa': 0x0000, 'type': 0, 'name': 'LG TV', 'power': 'on'},
            5: {'pa': 0x2000, 'type': 5, 'name': 'Denon AVR', 'power': 'on', 'vol': 30, 'mute': 0},
            4: {'pa': 0x2500, 'type': 4, 'name': 'Apple TV', 'power': 'on'},
        }
        self.deep = False      # the TV in deep standby: answers nothing
        self.sent = []         # (dest, opcode, operands)
        self.path = None       # the last Set Stream Path
        self.vol_presses = 0   # Volume keys pressed since the last release
        self.vol_pending = 0   # the held key's first step, not made (or reported) yet
        self.vol_polls = 0     # audio status asks since that press

    def standby(self, las):
        for la in las:
            self.dev[la]['power'] = 'standby'
        if 0 in las:
            self.deep = True   # an LG: the receiver and players follow it

    def answer(self, dest, data, reply):
        """The fake's line for one message"""
        with self.lock:
            op, args = data[0], data[1:]
            self.sent.append((dest, op, args))
            if dest == 15:
                if op == 0x36:
                    self.standby(list(self.dev))
                elif op == 0x86:
                    self.path = args[0] << 8 | args[1]
                return 'ACK'
            d = self.dev.get(dest)
            if d is None or (dest == 0 and self.deep):
                return 'NACK'
            hdr = '%X8' % dest
            if op == 0x83:
                return 'ACK %s84%04X%02X' % (hdr, d['pa'], d['type'])
            if op == 0x46:
                return 'ACK %s47%s' % (hdr, d['name'].encode().hex().upper())
            if op == 0x8F:
                return 'ACK %s90%02X' % (hdr, 0 if d['power'] == 'on' else 1)
            if op == 0x71:
                if 'vol' not in d:
                    return 'ABORT'
                if self.vol_pending:  # the first step shows on the second ask while the key is down
                    self.vol_polls += 1
                    if self.vol_polls >= 2:
                        d['vol'] += self.vol_pending
                        self.vol_pending = 0
                return 'ACK %s7A%02X' % (hdr, d['mute'] << 7 | d['vol'])
            if op == 0x04:  # Image View On
                d['power'] = 'on'
                return 'ACK'
            if op == 0x36:
                self.standby([0, 5, 4] if dest == 0 else [dest])
                return 'ACK'
            if op == 0x44:
                key = args[0]
                if key in (0x41, 0x42) and 'vol' in d:
                    self.vol_presses += 1
                    if self.vol_presses == 1:  # a quick tap is ignored: the key must stay down
                        self.vol_pending, self.vol_polls = (1 if key == 0x41 else -1), 0
                    else:  # every further press is a step of its own
                        d['vol'] += 1 if key == 0x41 else -1
                elif key == 0x43 and 'vol' in d and self.vol_presses == 0:
                    d['mute'] ^= 1
                    self.vol_presses = 1
                elif key == 0x6D:  # Power On Function
                    d['power'] = 'on'
                    if dest == 5:  # the receiver wakes the TV over its own link
                        self.deep = False
                        self.dev[0]['power'] = 'on'
                return 'ACK'
            if op == 0x45:
                self.vol_presses = self.vol_pending = 0
                return 'ACK'
            return 'ABORT' if reply else 'ACK'

    def keys(self, dest=None):
        with self.lock:
            return [a[0] for (d, op, a) in self.sent if op == 0x44 and (dest is None or d == dest)]

    def ops(self, dest=None):
        with self.lock:
            return [op for (d, op, a) in self.sent if dest is None or d == dest]

    def clear(self):
        with self.lock:
            self.sent = []


bus = Bus()


def serve_bus(path):
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(path)
    srv.listen(4)

    def conn(c):
        f = c.makefile('rw')
        for line in f:
            parts = line.split()
            if len(parts) != 3 or parts[0] != 'TX':
                f.write('ERR\n')
                f.flush()
                continue
            raw = bytes.fromhex(parts[1])
            ans = bus.answer(raw[0] & 0xF, raw[1:], int(parts[2], 16))
            f.write(ans + '\n')
            f.flush()

    def loop():
        while True:
            c, _ = srv.accept()
            threading.Thread(target=conn, args=(c,), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()


def inventory():
    dev = lambda i, target, src: {'id': i, 'name': i, 'type': 'plugin:' + PID, 'plugin': PID, 'stateSource': src,
                                  'config': {'target': target}}
    return {'devices': [dev('tv', 'tv', 'plugin'), dev('avr', 'audio', 'plugin'), dev('atv', '2.5.0.0', 'plugin'),
                        dev('xbox', '2.4.0.0', 'assumed'),
                        {'id': 'other', 'plugin': 'roku-ecp', 'stateSource': 'plugin', 'config': {'host': 'x'}}],
            'activities': []}


class HubApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != '/api/inventory':
            self.send_error(404)
            return
        body = json.dumps(inventory(), indent=2).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


def main():
    binary, work = sys.argv[1], sys.argv[2]
    os.makedirs(work, exist_ok=True)
    bus_path = os.path.join(work, 'bus.sock')
    hub_path = os.path.join(work, 'hub.sock')
    for p in (bus_path, hub_path):
        if os.path.exists(p):
            os.unlink(p)
    serve_bus(bus_path)
    api = http.server.ThreadingHTTPServer(('127.0.0.1', API_PORT), HubApi)
    threading.Thread(target=api.serve_forever, daemon=True).start()
    hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    hub.bind(hub_path)
    hub.settimeout(0.2)
    got = []

    def hub_recv():
        while True:
            try:
                got.append(json.loads(hub.recv(8192)))
            except socket.timeout:
                continue
            except OSError:
                return
    threading.Thread(target=hub_recv, daemon=True).start()

    def reply(rid, timeout=4):
        return wait_for(lambda: next((g for g in got if g.get('id') == rid), None), timeout)

    def last_state(dev, timeout=6, after=0):
        def find():
            for g in reversed(got[after:]):
                for s in g.get('states', []) if 'states' in g else []:
                    if s['device'] == dev:
                        return s
            return None
        return wait_for(find, timeout)

    plg = Plugin(binary, work, PID, {'HNG_CEC_DEVICE': 'unix:' + bus_path, 'HARMONY_HUB_SOCKET': hub_path})
    cfg = lambda t: {'config': {'target': t}}
    try:
        print('[-] state reports from the bus')
        s = last_state('tv')
        check('the TV is on', s and s['available'] and s['power'] == 'on')
        s = last_state('avr')
        check('the receiver: on, its volume and mute', s and s['power'] == 'on' and s['volume'] == 0.3 and s['muted'] is False)
        check('the Apple TV, by its HDMI address', (last_state('atv') or {}).get('power') == 'on')
        check('only devices whose state the plugin reports', all(
            s['device'] not in ('xbox', 'other') for g in got if 'states' in g for s in g['states']))

        print('[-] volume: one step per tap, though a quick press is ignored')
        bus.clear()
        plg.send('VolumeUp', id='v1', **cfg('audio'))
        check('VolumeUp answered ok', (reply('v1') or {}).get('ok') is True)
        check('one step up: 30 -> 31', bus.dev[5]['vol'] == 31)
        check('one press, held until the volume changed, then released',
              [o for o in bus.ops(5) if o in (0x44, 0x45)] == [0x44, 0x45] and bus.ops(5).count(0x71) >= 3)
        plg.send('VolumeDown', id='v2', **cfg('audio'))
        check('one step down: 31 -> 30', (reply('v2') or {}).get('ok') and bus.dev[5]['vol'] == 30)
        print('[-] held volume: down until the release')
        bus.clear()
        plg.send('VolumeUp', 'press', **cfg('audio'))
        plg.send('VolumeUp', 'repeat', **cfg('audio'))
        plg.send('VolumeUp', 'repeat', **cfg('audio'))
        plg.send('VolumeUp', 'release', **cfg('audio'))
        wait_for(lambda: 0x45 in bus.ops(5))
        check('three presses, one release', bus.keys(5).count(0x41) == 3 and bus.ops(5).count(0x45) == 1)
        check('held up: two steps', bus.dev[5]['vol'] == 32)
        bus.clear()
        plg.send('VolumeDown', 'press', **cfg('audio'))
        time.sleep(1.0)
        check('a lost release: the key is let go after 600 ms', [o for o in bus.ops(5) if o in (0x44, 0x45)] == [0x44, 0x45])
        print('[-] mute')
        plg.send('MuteOn', id='m1', **cfg('audio'))
        check('MuteOn mutes', (reply('m1') or {}).get('ok') and bus.dev[5]['mute'] == 1)
        bus.clear()
        plg.send('MuteOn', id='m2', **cfg('audio'))
        check('MuteOn when muted: nothing sent', (reply('m2') or {}).get('ok') and 0x44 not in bus.ops(5))
        plg.send('MuteOff', id='m3', **cfg('audio'))
        check('MuteOff unmutes', (reply('m3') or {}).get('ok') and bus.dev[5]['mute'] == 0)

        print('[-] inputs by HDMI address')
        plg.send('InputSelect', id='i1', **cfg('2.4.0.0'))
        check('InputSelect of a device outside CEC (the Xbox): Set Stream Path 2.4.0.0',
              (reply('i1') or {}).get('ok') and bus.path == 0x2400)
        plg.send('InputHdmi5', id='i2', **cfg('audio'))
        check("the receiver's HDMI 5 is 2.5.0.0", (reply('i2') or {}).get('ok') and bus.path == 0x2500)
        plg.send('InputHdmi2', id='i3', **cfg('tv'))
        check("the TV's HDMI 2 is 2.0.0.0", (reply('i3') or {}).get('ok') and bus.path == 0x2000)

        print('[-] keys to a player')
        bus.clear()
        for k in ('DirectionRight', 'Select', 'Back', 'Number7'):
            plg.send(k, **cfg('2.5.0.0'))
        wait_for(lambda: len(bus.keys(4)) == 4)
        check('right, select, back and 7 go to the Apple TV as pressed and released keys',
              bus.keys(4) == [0x04, 0x00, 0x0D, 0x27] and bus.ops(4).count(0x45) == 4)
        plg.send('Teleport', id='k1', **cfg('2.5.0.0'))
        r = reply('k1')
        check('an unknown command is refused', r and r['ok'] is False and 'unknown' in r.get('reason', ''))

        print('[-] power')
        mark = len(got)
        plg.send('PowerOff', id='p1', **cfg('tv'))
        check('PowerOff: Standby to the TV', (reply('p1') or {}).get('ok') and bus.deep)
        s = last_state('tv', after=mark)
        check('the TV in deep standby (no answer): reported off', s and s['available'] and s['power'] == 'off')
        check('the receiver it took along: standby', (last_state('avr', after=mark) or {}).get('power') == 'off')
        bus.clear()
        plg.send('PowerOn', id='p2', **cfg('tv'))
        check('PowerOn of a TV that does not answer: the receiver wakes it',
              (reply('p2') or {}).get('ok') and bus.dev[0]['power'] == 'on' and 0x6D in bus.keys(5))
        bus.clear()
        plg.send('PowerOn', id='p3', **cfg('tv'))
        check('PowerOn of a TV that answers: Image View On only', (reply('p3') or {}).get('ok') and 0x6D not in bus.keys())
        plg.send('PowerOffAll', id='p4', **cfg('tv'))
        check('PowerOffAll: Standby to every device', (reply('p4') or {}).get('ok') and
              all(d['power'] == 'standby' for d in bus.dev.values()))
        plg.send('VolumeUp', id='p5', **cfg('tv'))
        r = reply('p5')
        check('a key to a TV that does not answer: refused, with why', r and r['ok'] is False and 'did not answer' in r['reason'])
        plg.send('PowerOn', id='p6', **cfg('3.0.0.0'))
        r = reply('p6')
        check('a target that is not on the bus: refused, with why', r and r['ok'] is False and 'not on the HDMI-CEC bus' in r['reason'])

        print('[-] Find devices')
        bus.dev[0]['power'] = 'on'
        bus.deep = False
        plg.clear_status()
        plg.send('', 'start_pair')
        st = plg.status()
        check('lists the bus with addresses and names', st and st['ok'] and '0.0.0.0 TV (LG TV)' in st['message'] and
              '2.0.0.0 Audio system (Denon AVR)' in st['message'] and '2.5.0.0 Playback 1 (Apple TV)' in st['message'])
        check('the plugin keeps running', plg.proc.poll() is None)
    finally:
        rc = plg.stop()
        check('stops on SIGTERM', rc == 0)
        api.shutdown()
    if failures:
        print('--- plugin log ---')
        print(open(plg.log_path).read())
        print('[-] %d failed' % len(failures))
        sys.exit(1)
    print('[+] hdmi-cec passed')


if __name__ == '__main__':
    main()
