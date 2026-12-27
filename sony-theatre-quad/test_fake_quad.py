#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 pimw1
"""sony-theatre-quad against a fake Quad (TCP 127.0.0.1) and a fake Hub socket. No real device.

FakeQuad does what a real HT-A9M2 was measured to do: ACK for an input in standby that it ignores,
power "off" for 1.0 s after PowerOn, its own silent change to "tv" at 0.45 s and again right after
power on when HDMI was selected before, and a request lost when it is sent before the last answer.

Usage: test_fake_quad.py <bin> <work> [name ...]   (the scenarios run at the same time)"""
import concurrent.futures, json, os, shutil, socket, sys, tempfile, threading, time, traceback
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, wait_for  # noqa: E402

BIN, WORK, ONLY = sys.argv[1], sys.argv[2], sys.argv[3:]
ID, STANDBY = 'sony-theatre-quad', 'device is in standby'
P, V, I = 'main.power', 'main.volumestep', 'main.input'


class FakeQuad:
    def __init__(self, power='on', inp='hdmi1', volume=28, boot=1.0):
        self.s = {P: power, V: volume, I: inp}
        self.boot, self.never_on, self.starting = boot, False, None
        self.ignore_inputs = self.nak = self.mute = 0  # so many requests ignored after ACK / refused / unanswered
        self.revert_after = None                        # an input set goes back to tv after so long
        self.lie = False                                # an input notification that is not true
        self.off_on_input = False
        self.lose_on = self.lose_on_ack = 0             # so many PowerOn requests lost / carried out without ACK
        self.lose_reads = self.err_reads = 0            # so many reads unanswered / answered ERR
        self.dead = set()                               # connections that take data and never answer
        self.err_sets = 0                               # so many inputs carried out, but answered ERR
        self.lose_off = self.lose_off_ack = 0           # so many PowerOff requests lost / carried out without ACK
        self.err_off = 0                                # carried out, but answered ERR
        self.ignore_off = 0                             # acknowledged, and nothing happens
        self.refuse_until = 0                           # connections before that are closed at once
        self.reads = {'ERR': 0, 'lost': 0}
        self.style = 'plain'                            # split, joined
        self.log, self.overlaps, self.clients, self.lock = [], 0, [], threading.RLock()
        self.trail = []                                 # what the plugin can know of the power: (time, what)
        self.old_answer = 0                             # so many "off" reads answered after an "on" notification
        self.err_after_old = 0
        self.slow_reads = 0                             # so many reads answered 0.3 s late
        self.on_at = None
        self.accepted = 0
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(('127.0.0.1', 0))
        self.port = self.srv.getsockname()[1]
        self.srv.listen(4)
        threading.Thread(target=self.accept, daemon=True).start()

    def later(self, secs, fn):
        t = threading.Timer(secs, fn)
        t.daemon = True
        t.start()

    def tx(self, c, *objs):
        b = ''.join(json.dumps(o, separators=(',', ':')) for o in objs).encode()
        try:
            if self.style == 'split':
                for i in range(0, len(b), 7):
                    c.sendall(b[i:i + 7])
                    time.sleep(0.002)
            else:
                c.sendall(b)
        except OSError:
            pass

    def notify(self, f, v):
        with self.lock:
            if f == P and v == 'on':
                self.trail.append((time.monotonic(), 'on notified'))
            for c in list(self.clients):
                self.tx(c, {'feature': f, 'type': 'notify', 'value': str(v)},
                        {'feature': 'audio.voicezoom3', 'type': 'notify', 'value': 'off'})

    def set(self, f, v, tell=True):
        with self.lock:
            self.s[f] = v
            if f == P and v == 'on':
                self.on_at = time.monotonic()
        if tell:
            self.notify(f, v)

    def start(self):
        """PowerOn, by the plugin or by the Sony remote"""
        if self.s[P] == 'on' or self.starting or self.never_on:
            return
        me = self.starting = object()
        before = self.s[I]

        def own_input():
            if self.starting is me and before == 'hdmi1':
                self.set(I, 'tv', tell=False)

        def on():
            if self.starting is not me:
                return
            self.set(P, 'on')
            if before == 'hdmi1':
                self.later(0.045, lambda: self.set(I, 'tv', tell=False))
            self.starting = None
        self.later(self.boot * 0.45, own_input)
        self.later(self.boot, on)

    def handle(self, c, m):
        f, t0 = m['feature'], time.monotonic()
        with self.lock:
            if m['type'] == 'get' and f == P:
                lost = c in self.dead or self.lose_reads or (self.mute and not self.err_reads)
                self.trail.append((t0 + 1.0, 'unanswered') if lost else
                                  (t0, 'ERR' if self.err_reads else 'old' if self.old_answer else 'read ' + self.s[P]))
            if c in self.dead:
                return
            self.log.append((t0, m['type'], f, m.get('value'), self.s[P]))
            if m['type'] == 'set' and f == P and m['value'] == 'on':
                if self.lose_on:
                    self.lose_on -= 1
                    return
                if self.lose_on_ack:
                    self.lose_on_ack -= 1
                    self.start()
                    return
            if m['type'] == 'get' and self.lose_reads:
                self.lose_reads -= 1
                self.reads['lost'] += 1
                return
            if m['type'] == 'get' and self.err_reads:
                self.err_reads -= 1
                self.reads['ERR'] += 1
                self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR'})
                return
            if self.mute:
                self.mute -= 1
                return
            if m['type'] == 'get' and self.slow_reads:
                self.slow_reads -= 1
                self.later(0.3, lambda: self.tx(c, {'feature': f, 'id': m['id'], 'type': 'result', 'value': str(self.s[f])}))
                return
            if m['type'] == 'get':
                r = {'feature': f, 'id': m['id'], 'type': 'result', 'value': str(self.s[f])}
                if f == P and self.old_answer:
                    self.old_answer -= 1
                    self.err_reads = self.err_after_old
                    self.set(P, 'on')
                    r['value'] = 'off'
                if self.style == 'joined':
                    self.tx(c, {'feature': 'audio.nightmode', 'type': 'notify', 'value': '}{"\\'}, r,
                            {'feature': 'system.autostandby', 'type': 'notify', 'value': 'off'})
                else:
                    self.tx(c, r)
                return
            if m['type'] == 'set' and f == P and m['value'] == 'off':
                if self.lose_off:
                    self.lose_off -= 1
                    return
                if self.lose_off_ack or self.err_off:
                    if self.lose_off_ack:
                        self.lose_off_ack -= 1
                    else:
                        self.err_off -= 1
                        self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR'})
                    self.later(0.045, lambda: self.set(P, 'off'))
                    return
                if self.ignore_off:
                    self.ignore_off -= 1
                    self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ACK'})
                    return
            if self.err_sets and f == I:
                self.err_sets -= 1
                self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'ERR'})
                self.later(0.04, lambda: self.set(I, m['value']))
                return
            nak = self.nak
            self.nak = max(0, nak - 1)
            self.tx(c, {'id': m['id'], 'type': 'result', 'value': 'NAK' if nak else 'ACK'})
            if nak:
                return
            v = m['value']
            if f == P:
                if v == 'on':
                    self.start()
                else:
                    self.starting = None
                    self.later(0.045, lambda: self.set(P, 'off'))
            elif f == V:
                if self.s[P] == 'on':
                    self.later(0.01, lambda: self.set(V, int(v)))
            elif self.s[P] == 'on' or self.starting:
                if self.off_on_input:
                    self.set(P, 'off', tell=False)
                elif self.ignore_inputs:
                    self.ignore_inputs -= 1
                    if self.lie:
                        self.later(0.1, lambda: self.notify(I, v))
                else:
                    self.later(0.04, lambda: self.set(I, v))
                    if self.revert_after:
                        self.later(self.revert_after, lambda: self.set(I, 'tv', tell=False))
            # in standby: acknowledged, ignored

    def accept(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            if time.monotonic() < self.refuse_until:
                c.close()
                continue
            self.accepted += 1
            self.clients.append(c)
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        buf = b''
        while True:
            try:
                d = c.recv(4096)
            except OSError:
                d = b''
            if not d:
                break
            buf += d
            lines = buf.split(b'\n')
            buf = lines.pop()
            if len(lines) > 1:  # sent before the last answer: the real Quad lost one
                self.overlaps += 1
                lines = lines[:1]
            for ln in lines:
                time.sleep(0.003)
                self.handle(c, json.loads(ln))
        if c in self.clients:
            self.clients.remove(c)
            self.trail.append((time.monotonic(), 'connection lost'))

    def drop(self):
        for c in list(self.clients):
            c.shutdown(socket.SHUT_RDWR)

    def close(self):
        self.srv.shutdown(socket.SHUT_RDWR)
        self.srv.close()
        self.drop()

    def close_port(self):
        """from now on a connection is refused (RST), and the ones there are end"""
        self.close()

    def open_port(self):
        s = socket.socket()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(('127.0.0.1', self.port))
        s.listen(4)
        self.srv = s
        threading.Thread(target=self.accept, daemon=True).start()

    def sets(self, f=None):
        return [x for x in list(self.log) if x[1] == 'set' and (f is None or x[2] == f)]


class Bench:
    """One fake Quad, one fake Hub and one plugin"""

    def __init__(self, name, inputs=True, source='plugin', online=True, **quad):
        self.name, self.lines, self.bad = name, [], 0
        self.p, self.log, self.ended = None, '', False
        self.q = FakeQuad(**quad)
        self.dir = tempfile.mkdtemp(prefix='quad-')  # a socket path has 108 bytes
        self.hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.hub.bind(self.dir + '/hub.sock')
        self.replies, self.reports, self.n = {}, [], 0
        self.false_off, self.unread, self.offs_reported = [], [], 0
        threading.Thread(target=self.listen, daemon=True).start()
        self.cfg = {'host': '127.0.0.1', 'port': self.q.port}
        dev = {'id': '7', 'name': 'Quad', 'plugin': ID, 'config': self.cfg, 'stateSource': source}
        if inputs:
            dev['inputs'] = [{'name': 'TV (eARC)', 'command': 'InputTV'}, {'name': 'Speler "HDMI"', 'command': 'InputHDMI'}]
        self.devices = self.dir + '/devices.json'
        json.dump({'devices': [{'id': 1, 'config': [1, {'a': None}], 'inputs': None, 'x': 'é\\"'}, dev]}, open(self.devices, 'w'))
        if not online:
            self.q.close()
        self.p = Plugin(BIN, self.dir, ID, {'HARMONY_HUB_SOCKET': self.dir + '/hub.sock', 'HARMONY_DEVICES_FILE': self.devices})
        if online:
            wait_for(lambda: len(self.q.log) >= 2)
            time.sleep(1.4 if self.q.s[P] == 'on' else 0.2)  # a Quad found on is trusted after 1 s
            self.q.log.clear()

    def listen(self):
        while True:
            try:
                m = json.loads(self.hub.recv(8192))
            except OSError:
                return
            if 'states' in m:
                # for every scenario: "off" is reported only when it is (0.3 s: a report on its way)
                if m['states'][0]['power'] == 'off' and self.q.s[P] == 'on' and time.monotonic() - (self.q.on_at or 0) > 0.3:
                    self.false_off.append((time.monotonic(), m['states'][0]))
                if m['states'][0]['power'] == 'off':
                    self.offs_reported += 1
                    why = self.unread_off(time.monotonic())
                    if why:
                        self.unread.append(why)
                self.reports.append((time.monotonic(), m['states'][0]))
            else:
                self.replies.setdefault(m['id'], []).append((time.monotonic(), m['ok'], m.get('reason', '')))

    def unread_off(self, now):
        """None when the last the plugin could know is a read that said off, not longer ago than two polls.
        0.15 s: what is on its way counts neither for nor against it"""
        with self.q.lock:
            trail = list(self.q.trail)
        if any(w == 'read off' and now - 0.15 < t <= now for t, w in trail):
            return None
        known = sorted(x for x in trail if x[0] <= now - 0.15)
        if known and known[-1][1] == 'read off' and now - known[-1][0] < 30:
            return None
        return now, known[-3:]

    def send(self, cmd, action='tap', value=0, rid=True):
        self.n += 1
        i = 'r%d' % self.n
        extra = {'id': i} if rid else {}
        self.p.send(cmd, action, device_id='7', device_name='Quad', value=value, config=self.cfg, **extra)
        return i

    def reply(self, i, timeout=6):
        r = wait_for(lambda: self.replies.get(i), timeout)
        return r[0] if r else (0, None, 'NO REPLY')

    def check(self, what, ok, seen=''):
        self.lines.append('  %s %s: %s%s' % ('PASS' if ok else 'FAIL', self.name, what, '' if ok else '   <- %r' % (seen,)))
        self.bad += not ok

    def ok(self, what, i, timeout=6):
        r = self.reply(i, timeout)
        self.check(what, r[1] is True, r)
        return r[0]

    def fails(self, what, i, reason, timeout=6):
        r = self.reply(i, timeout)
        self.check(what, r[1] is False and reason in r[2], r)
        return r[0]

    def last(self):
        return self.reports[-1][1] if self.reports else {}

    def end(self, power_on=0):
        self.check('PowerOn sent %d times' % power_on, [x[3] for x in self.q.sets(P)].count('on') == power_on, self.q.sets(P))
        self.check('one request at a time', self.q.overlaps == 0, self.q.overlaps)
        self.check('never reported off while it was on', not self.false_off, self.false_off)
        self.check('off reported only after a read that still counts', not self.unread, self.unread)
        self.check('one reply for each command', all(len(r) == 1 for r in self.replies.values()), self.replies)
        code = self.p.stop()
        self.check('stops cleanly', code == 0, code)
        self.cleanup()

    def cleanup(self):
        """also after an exception: no plugin and no folder is left behind, the log is kept for the report"""
        if self.ended:
            return
        self.ended = True
        if self.p:
            if self.p.proc.poll() is None:
                self.p.stop()
            self.p.log.close()
            with open(self.p.log_path, errors='replace') as f:
                self.log = f.read()
        self.q.srv.close()
        self.hub.close()
        shutil.rmtree(self.dir, ignore_errors=True)


def standby(name):
    """1-3: off, an input comes: refused, nothing sent, not turned on, whatever the ACK"""
    b = Bench(name, power='off')
    for cmd in ('InputHDMI', 'InputTV', 'InputHDMI'):
        b.fails(cmd + ' in standby is refused', b.send(cmd), STANDBY)
    time.sleep(1.5)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.check('still off', b.q.s[P] == 'off')
    b.fails('volume in standby is refused', b.send('VolumeUp'), STANDBY)
    b.check('nothing was set at all', not b.q.sets(), b.q.sets())
    b.check('reported off, no input', b.last().get('power') == 'off' and b.last().get('input') is None, b.last())
    i = b.send('PowerOn')
    b.ok('PowerOn afterwards works', i)
    time.sleep(2.6)
    b.check('the refused input is not applied later', not b.q.sets(I) and b.q.s[I] == 'tv', b.q.sets())
    b.end(power_on=1)


def standby_unnoticed(name):
    """the Quad went off and its notification got lost: the fresh read finds it"""
    b = Bench(name)
    b.q.set(P, 'off', tell=False)
    b.fails('InputTV is refused', b.send('InputTV'), STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.end()


def standby_after_ack(name):
    """3: it goes off between the power read and the input: ACK is no success"""
    b = Bench(name)
    b.q.off_on_input = True
    b.fails('InputTV is refused after its ACK', b.send('InputTV'), STANDBY)
    b.check('one request, no retry in standby', len(b.q.sets(I)) == 1, b.q.sets())
    b.end()


def queued(name, cmd='InputHDMI', want='hdmi1', before='hdmi1', boot=1.0, gap=0.0):
    """4-5: PowerOn, then an input: sent 1 s after a read said on, then verified"""
    b = Bench(name, power='off', inp=before, boot=boot)
    t = time.monotonic()
    on = b.send('PowerOn')
    time.sleep(gap)
    i = b.send(cmd)
    t_on = b.ok('PowerOn', on, boot + 3)
    b.check('PowerOn answered only when it is on', b.q.on_at and t_on >= b.q.on_at, (t_on, b.q.on_at))
    t_in = b.ok(cmd, i, boot + 5)
    sets = b.q.sets(I)
    b.check('one input request', len(sets) == 1, sets)
    first_on = b.q.on_at
    b.check('sent 1.0 to 1.3 s after power on', 1.0 <= sets[0][0] - first_on <= 1.3, sets[0][0] - first_on)
    b.check('two reads of the input before the reply',
            len([x for x in b.q.log if x[1:3] == ('get', I) and sets[0][0] < x[0] < t_in]) >= 2, b.q.log)
    b.check('the Quad is on ' + want, b.q.s[I] == want, b.q.s)
    if boot <= 1:
        b.check('answered within 5 s', t_in - t < 5, t_in - t)
    name_of = {'tv': 'TV (eARC)', 'hdmi1': 'Speler "HDMI"'}[want]
    b.check('state reported', wait_for(lambda: b.last().get('input') == name_of), b.last())
    early = [r for at, r in b.reports if r['input'] and at < first_on + 1.0]
    b.check('no input reported while it started', not early, early)
    b.end(power_on=1)


def queued_tv(name):
    queued(name, 'InputTV', 'tv', 'hdmi1')


def queued_from_tv(name):
    queued(name, 'InputHDMI', 'hdmi1', 'tv', gap=0.5)


def queued_slow_start(name):
    queued(name, boot=3.0)


def queued_latest(name):
    """two inputs while it starts: the later one counts"""
    b = Bench(name, power='off')
    b.send('PowerOn')
    a, c = b.send('InputTV'), b.send('InputHDMI')
    b.fails('the first is replaced', a, 'replaced')
    b.ok('the second', c)
    b.check('only hdmi1 was requested', [x[3] for x in b.q.sets(I)] == ['hdmi1'], b.q.sets())
    b.end(power_on=1)


def never_on(name):
    """PowerOn is acknowledged and nothing happens: both fail"""
    b = Bench(name, power='off')
    b.q.never_on = True
    on, i = b.send('PowerOn'), b.send('InputHDMI')
    b.fails('PowerOn', on, 'did not turn on', 20)
    b.fails('the queued input', i, STANDBY, 20)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.end(power_on=1)


def power_on_refused(name):
    b = Bench(name, power='off')
    b.q.nak = 1
    on, i = b.send('PowerOn'), b.send('InputTV')
    b.fails('PowerOn with NAK', on, 'refused')
    b.fails('the queued input', i, STANDBY)
    b.end(power_on=1)


def sony_remote(name):
    """turned on by its own remote: an input right after power on waits as well"""
    b = Bench(name, power='off')
    b.q.start()
    wait_for(lambda: b.q.s[P] == 'on')
    b.ok('InputHDMI', b.send('InputHDMI'))
    sets = b.q.sets(I)
    b.check('sent 1 s after power on', len(sets) == 1 and sets[0][0] - b.q.on_at >= 1.0, sets)
    b.check('it is on hdmi1', b.q.s[I] == 'hdmi1')
    b.end()


def retry(name):
    """5: ACK, but the input did not change: sent once more, also with a notification that lies"""
    b = Bench(name, inp='tv')
    b.q.ignore_inputs, b.q.lie = 1, True
    b.ok('InputHDMI works at the retry', b.send('InputHDMI'))
    b.check('two requests', len(b.q.sets(I)) == 2, b.q.sets())
    b.q.log.clear()
    b.q.ignore_inputs = 9
    b.fails('InputTV that never works', b.send('InputTV'), 'did not keep')
    b.check('one retry only', len(b.q.sets(I)) == 2, b.q.sets())
    b.q.log.clear()
    b.q.ignore_inputs, b.q.nak = 0, 1
    b.ok('InputTV after one NAK', b.send('InputTV'))
    b.q.nak = 9
    b.fails('InputHDMI with NAK', b.send('InputHDMI'), 'refused the input')
    b.check('one retry only', len(b.q.sets(I)) == 4, b.q.sets())
    b.end()


def retry_after_start(name):
    """the input holds for the first read and is gone at the second"""
    b = Bench(name, power='off')
    b.q.revert_after = 0.7
    b.send('PowerOn')
    i = b.send('InputHDMI')
    wait_for(lambda: len(b.q.sets(I)) == 1, 5)
    b.q.later(0.5, lambda: setattr(b.q, 'revert_after', None))
    b.ok('InputHDMI works at the retry', i)
    b.check('two requests', len(b.q.sets(I)) == 2, b.q.sets())
    b.check('it is on hdmi1', b.q.s[I] == 'hdmi1')
    b.end(power_on=1)


def lost_answers(name):
    b = Bench(name, inp='tv')
    b.q.mute = 1
    b.ok('InputHDMI after a lost power read', b.send('InputHDMI'))
    b.q.mute = 9
    b.fails('no answers at all', b.send('InputTV'), 'did not answer', 8)
    b.q.mute = 0
    b.check('reported unavailable', any(not r['available'] for _, r in b.reports), b.reports)
    b.ok('a command connects again', b.send('InputTV'), 8)
    b.end()


def framing(name):
    b = Bench(name, inp='tv')
    for style, cmd, want in (('split', 'InputHDMI', 'hdmi1'), ('joined', 'InputTV', 'tv')):
        b.q.style = style
        b.ok('%s objects' % style, b.send(cmd))
        b.check(want, b.q.s[I] == want)
    b.end()


def volume(name):
    b = Bench(name)
    b.ok('VolumeUp', b.send('VolumeUp'))
    b.check('29', b.q.s[V] == 29, b.q.s)
    b.ok('VolumeDown', b.send('VolumeDown'))
    b.check('28', b.q.s[V] == 28, b.q.s)
    b.ok('Volume 20', b.send('Volume', value=20))
    b.check('20', b.q.s[V] == 20, b.q.s)
    b.fails('Volume 101', b.send('Volume', value=101), 'range')
    b.send('VolumeUp', 'press')
    for _ in range(5):
        time.sleep(0.1)
        b.send('VolumeUp', 'repeat', rid=False)
    b.send('VolumeUp', 'release', rid=False)
    b.check('a held key: one step for each beat', wait_for(lambda: b.q.s[V] == 26), b.q.s)
    b.q.set(V, 40)
    b.check('volume reported', wait_for(lambda: b.last().get('volume') == 0.4), b.last())
    b.q.mute = 1  # 1 s without an answer while the key is held
    b.send('VolumeUp', 'press')
    for _ in range(20):
        time.sleep(0.02)
        b.send('VolumeUp', 'repeat', rid=False)
    time.sleep(1.5)
    b.check('no jump after a stall', 41 <= b.q.s[V] <= 45, b.q.s)
    b.end()


def power_off(name):
    b = Bench(name)
    b.ok('PowerOff', b.send('PowerOff'))
    b.check('off', b.q.s[P] == 'off')
    b.check('reported', wait_for(lambda: b.last().get('power') == 'off' and b.last()['input'] is None), b.last())
    # while it starts: PowerOff waits until the Quad is on, "off" before that proves nothing
    on, i = b.send('PowerOn'), b.send('InputHDMI')
    time.sleep(0.3)
    off = b.send('PowerOff')
    b.fails('PowerOff cancels the queued input', i, 'cancelled')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(1.5)
    b.check('it stays off', b.q.s[P] == 'off', b.q.s)
    b.check('no input request sent', not b.q.sets(I), b.q.sets())
    b.end(power_on=1)


def reconnect(name):
    b = Bench(name, inp='tv')
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.sets(I))
    b.q.drop()
    b.ok('an input whose connection is lost goes on', i)
    b.check('it was not sent again', len(b.q.sets(I)) == 1 and b.q.s[I] == 'hdmi1', b.q.sets(I))
    v = b.send('VolumeUp')
    wait_for(lambda: b.q.sets(V))
    b.q.lose_reads = 9
    time.sleep(0.05)
    b.q.drop()
    b.q.lose_reads = 0
    b.check('a volume whose connection is lost is answered', wait_for(lambda: b.replies.get(v), 6), b.replies)
    b.ok('the next command connects again', b.send('InputTV'))
    b.check('available', wait_for(lambda: b.last().get('available') and b.last().get('power') == 'on'), b.last())
    b.end()


def unreachable(name):
    b = Bench(name, online=False)
    t = time.monotonic()
    t_in = b.fails('InputTV', b.send('InputTV'), 'did not answer')
    b.check('told within the 5 s the Hub listens', 4.4 <= t_in - t < 5, t_in - t)
    t = time.monotonic()
    b.fails('VolumeUp, at once', b.send('VolumeUp'), 'did not answer', 2)
    t = time.monotonic()
    t_on = b.fails('PowerOn', b.send('PowerOn'), 'did not answer', 20)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.check('reported unavailable', wait_for(lambda: b.last().get('available') is False) and b.last()['power'] == 'unknown', b.last())
    b.end()


def reports(name):
    b = Bench(name, inputs=False)
    b.check('default names without a list', wait_for(lambda: b.last().get('input') == 'HDMI'), b.last())
    b.q.set(I, 'spotify')
    b.check('another source is null', wait_for(lambda: b.last().get('input') is None), b.last())
    b.q.set(I, 'tv')
    b.check('TV', wait_for(lambda: b.last().get('input') == 'TV'), b.last())
    b.fails('unknown command', b.send('InputSpotify'), 'unknown command')
    # what a "verified" step of an activity looks at: a report made after the command, changed or not
    time.sleep(1.3)
    t = b.ok('InputTV while on TV', b.send('InputTV'))
    b.check('reported again though nothing changed',
            wait_for(lambda: b.reports[-1][0] > t and b.last()['input'] == 'TV', 2), b.reports[-1])
    time.sleep(1.3)
    b.q.ignore_inputs = 2
    t = b.fails('InputHDMI that does not work', b.send('InputHDMI'), 'did not keep')
    b.check('the input it kept is reported again',
            wait_for(lambda: b.reports[-1][0] > t and b.last()['input'] == 'TV', 2), b.reports[-1])
    times = [t for t, _ in b.reports]
    b.check('at most one report a second', all(y - x >= 0.95 for x, y in zip(times, times[1:])), times)
    # the user turns the state source off: read again after config_changed, nothing reported
    d = json.load(open(b.devices))
    d['devices'][1]['stateSource'] = 'assumed'
    json.dump(d, open(b.devices + '.t', 'w'))
    os.rename(b.devices + '.t', b.devices)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    s.sendto(json.dumps({'event': 'config_changed', 'data': {'files': ['devices']}}).encode(), b.p.sock)
    time.sleep(0.3)
    n = len(b.reports)
    b.q.set(V, 10)
    time.sleep(1.5)
    b.check('no report for a device with another source', len(b.reports) == n, b.reports[n:])
    b.end()


def slow_start(name):
    """a start longer than the 5 s the Hub listens for a reply: nothing is claimed early, the real
    result still comes, and the state reports show it (what a "verified" step waits for)"""
    b = Bench(name, power='off', boot=5.5)
    t = time.monotonic()
    on, i = b.send('PowerOn'), b.send('InputHDMI')
    time.sleep(5.2)
    b.check('no reply before the result is known', not b.replies, b.replies)
    b.ok('PowerOn', on)
    t_in = b.ok('InputHDMI', i)
    b.check('later than 5 s', t_in - t > 5, t_in - t)
    b.check('state reported', wait_for(lambda: b.last().get('input') == 'Speler "HDMI"'), b.last())
    b.end(power_on=1)


def started(b, on, i, sends=1, t_max=16, inputs=1):
    """PowerOn and the queued InputHDMI worked in spite of a fault, by the rules of a normal start"""
    t_on = b.ok('PowerOn', on, t_max)
    b.check('answered only when it is on', b.q.on_at and t_on >= b.q.on_at, (t_on, b.q.on_at))
    t_in = b.ok('the queued input', i, t_max)
    sets = b.q.sets(I)
    b.check('input requests: %d' % inputs, len(sets) == inputs, sets)
    b.check('no input within 1.0 s of power on', all(x[0] - b.q.on_at >= 1.0 for x in sets), sets)
    b.check('two fresh reads before the reply',
            len([x for x in b.q.log if x[1:3] == ('get', I) and sets[0][0] < x[0] < t_in]) >= 2, b.q.log)
    b.check('the Quad is on hdmi1', b.q.s[I] == 'hdmi1', b.q.s)
    b.check('state reported', wait_for(lambda: b.last().get('input') == 'Speler "HDMI"'), b.last())
    b.end(power_on=sends)
    return t_on, t_in


def pair(b):
    return b.send('PowerOn'), b.send('InputHDMI')


def start_drop(name):
    """fault 1: the connection is lost during the start"""
    b = Bench(name, power='off', boot=2.0)
    n = b.q.accepted
    on, i = pair(b)
    time.sleep(0.5)
    b.q.drop()
    b.check('no reply because of it', not b.replies and not time.sleep(0.5) and not b.replies, b.replies)
    b.check('connected again', b.q.accepted == n + 1, b.q.accepted)
    started(b, on, i)


def start_drop_refused(name):
    """fault 1: and no new connection for 3 s; ACK was given, so PowerOn is not sent again"""
    b = Bench(name, power='off', boot=1.5)
    on, i = pair(b)
    time.sleep(0.4)
    b.q.refuse_until = time.monotonic() + 3
    b.q.drop()
    started(b, on, i)


def start_drop_settle(name):
    """the connection is lost in the 1.0 s after power on: the queued input is still carried out"""
    b = Bench(name, power='off')
    on, i = pair(b)
    b.ok('PowerOn', on)
    time.sleep(0.3)
    b.q.drop()
    t = time.monotonic()
    t_in = b.ok('the queued input', i, 8)
    sets = b.q.sets(I)
    b.check('one input request, 1.0 s after the new connection', len(sets) == 1 and sets[0][0] - t >= 1.0, sets)
    b.check('the Quad is on hdmi1', b.q.s[I] == 'hdmi1' and t_in, b.q.s)
    b.end(power_on=1)


def start_drop_input_sent(name):
    """the connection is lost just after the input was sent: read first, not sent blindly again"""
    b = Bench(name, power='off')
    on, i = pair(b)
    wait_for(lambda: b.q.sets(I), 5)
    time.sleep(0.1)
    b.q.drop()
    started(b, on, i)


def start_drop_input_lost(name):
    """the same, and the input did not hold: one retry, over both connections together"""
    b = Bench(name, power='off')
    b.q.ignore_inputs = 9
    on, i = pair(b)
    wait_for(lambda: b.q.sets(I), 5)
    time.sleep(0.1)
    b.q.drop()
    b.ok('PowerOn', on)
    b.fails('the queued input', i, 'did not keep', 10)
    b.check('two requests in all', len(b.q.sets(I)) == 2, b.q.sets(I))
    b.end(power_on=1)


def start_unanswered(name):
    """fault 2: four reads in a row unanswered (the connection is given up after three)"""
    b = Bench(name, power='off', boot=5.0)
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.lose_reads = 4
    started(b, on, i)


def start_err(name):
    """fault 3: ERR to five reads"""
    b = Bench(name, power='off', boot=2.0)
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.err_reads = 5
    started(b, on, i)


def start_err_input(name):
    """ERR to the reads of the queued input, after PowerOn worked"""
    b = Bench(name, power='off')
    on, i = pair(b)
    b.ok('PowerOn', on)
    b.q.err_reads = 3
    b.ok('the queued input', i, 8)
    b.check('ERR was given', b.q.reads['ERR'] == 3, b.q.reads)
    b.check('one input request', len(b.q.sets(I)) == 1 and b.q.s[I] == 'hdmi1', b.q.sets())
    b.end(power_on=1)


def start_lost_request(name):
    """fault 4: the PowerOn request is lost: sent again"""
    b = Bench(name, power='off')
    b.q.lose_on = 1
    on, i = pair(b)
    started(b, on, i, sends=2)
    s = b.q.sets(P)
    b.check('no sooner than 1.5 s', s[1][0] - s[0][0] >= 1.5, s)


def start_lost_ack(name):
    """only the ACK is lost: the Quad starts, no second PowerOn"""
    b = Bench(name, power='off')
    b.q.lose_on_ack = 1
    started(b, *pair(b))


def start_lost_ack_slow(name):
    """the same with a slow start: the second PowerOn gets NAK, the first still counts"""
    b = Bench(name, power='off', boot=4.0)
    b.q.lose_on_ack = 1
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.nak = 1
    started(b, on, i, sends=2)


def start_dead(name):
    """fault 5: the connection died in standby without a word"""
    b = Bench(name, power='off')
    b.q.dead.update(b.q.clients)
    t = time.monotonic()
    t_on, _ = started(b, *pair(b), sends=1)
    b.check('PowerOn within 3.5 s: a dead connection is given up after one lost answer', t_on - t < 3.5, t_on - t)


def start_mixed(name):
    """a dead connection, a lost request, ERR, unanswered reads and a lost connection in one start"""
    b = Bench(name, power='off', boot=4.0)
    b.q.dead.update(b.q.clients)
    b.q.lose_on = 1
    on, i = pair(b)
    wait_for(lambda: b.q.starting, 8)
    b.q.err_reads, b.q.lose_reads = 2, 1
    time.sleep(1.8)
    b.q.drop()
    started(b, on, i, sends=2)


def limit(b, on, i, t, why, why_in):
    t_on = b.fails('PowerOn', on, why, 20)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.fails('the queued input', i, why_in, 4)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.check('not reported on', not [r for _, r in b.reports if r['power'] == 'on'], b.reports)


def limit_gone(name):
    """the Quad is gone after PowerOn: given up at 15 s, and nothing is carried out afterwards"""
    b = Bench(name, power='off')
    b.q.never_on = True
    t = time.monotonic()
    on, i = pair(b)
    time.sleep(0.4)
    b.q.refuse_until = time.monotonic() + 15.5
    b.q.drop()
    limit(b, on, i, t, 'did not answer', 'did not answer')
    b.q.never_on = False
    b.check('connected again later', wait_for(lambda: b.last().get('power') == 'off' and b.last()['available'], 9), b.last())
    b.fails('an input is refused as before', b.send('InputHDMI'), STANDBY)
    b.check('still off', b.q.s[P] == 'off' and not b.q.sets(I), b.q.s)
    b.end(power_on=1)


def limit_silent(name):
    """connections are accepted and nothing is ever answered"""
    b = Bench(name, power='off')
    b.q.mute = 10 ** 6
    t = time.monotonic()
    on, i = pair(b)
    limit(b, on, i, t, 'did not answer', 'did not answer')
    b.check('no more than 3 PowerOn', len(b.q.sets(P)) <= 3, b.q.sets(P))
    b.end(power_on=len(b.q.sets(P)))


def limit_err(name):
    b = Bench(name, power='off')
    b.q.never_on = True
    t = time.monotonic()
    on, i = pair(b)
    wait_for(lambda: b.q.sets(P))
    b.q.err_reads = 10 ** 6
    limit(b, on, i, t, 'did not turn on', 'refused the status request')
    b.end(power_on=1)


def limit_lost_requests(name):
    """every PowerOn is lost: three in all"""
    b = Bench(name, power='off')
    b.q.lose_on = 10 ** 6
    t = time.monotonic()
    on, i = pair(b)
    limit(b, on, i, t, 'did not turn on', STANDBY)
    b.end(power_on=3)


def start_drop_power_off(name):
    """PowerOff behind PowerOn survives as well, and still cancels the input"""
    b = Bench(name, power='off', boot=1.5)
    on, i = pair(b)
    time.sleep(0.2)
    off = b.send('PowerOff')
    b.fails('the input is cancelled', i, 'cancelled')
    b.q.drop()
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(1.5)
    b.check('it stays off, no input sent', b.q.s[P] == 'off' and not b.q.sets(I), b.q.sets())
    b.end(power_on=1)


def start_drop_new_input(name):
    """an input that arrives while there is no connection, during the start: queued like the others"""
    b = Bench(name, power='off', boot=2.5)
    on = b.send('PowerOn')
    time.sleep(0.4)
    b.q.refuse_until = time.monotonic() + 1.0
    b.q.drop()
    time.sleep(0.3)
    started(b, on, b.send('InputHDMI'))


# ---- 0.1.1, finding 2: no connection when PowerOn comes

def refused(name, back, **quad):
    """the port is closed when PowerOn and an input come, and opens after `back` seconds"""
    b = Bench(name, power='off', **quad)
    b.q.close_port()
    time.sleep(0.4)
    t = time.monotonic()
    on, i = pair(b)
    time.sleep(back)
    b.check('no reply because of it', not b.replies, b.replies)
    b.q.open_port()
    return b, on, i, t


def refused_once(name):
    b, on, i, t = refused(name, 0.1)
    t_on, _ = started(b, on, i)
    b.check('power was read before PowerOn', b.q.log[0][1:3] == ('get', P), b.q.log[:3])
    b.check('PowerOn within 2 s', t_on - t < 2, t_on - t)


def refused_several(name):
    b, on, i, t = refused(name, 4.0)
    t_on, _ = started(b, on, i)
    b.check('power was read before PowerOn', b.q.log[0][1:3] == ('get', P), b.q.log[:3])
    b.check('soon after the port opened', t_on - t < 6, t_on - t)


def refused_late(name):
    """the 15 s count from PowerOn, not from the connection: a start that ends later has failed"""
    b, on, i, t = refused(name, 13.0, boot=4.0)
    t_on = b.fails('PowerOn', on, 'did not turn on', 6)
    b.check('after 15 s', 14.9 <= t_on - t <= 15.6, t_on - t)
    b.fails('the queued input', i, STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end(power_on=1)


def refused_all(name):
    b = Bench(name, power='off')
    b.q.close_port()
    time.sleep(0.4)
    t = time.monotonic()
    on, i = pair(b)
    limit(b, on, i, t, 'did not answer', 'did not answer')
    b.q.open_port()
    b.check('connected again later', wait_for(lambda: b.last().get('available'), 10), b.last())
    b.check('nothing is carried out afterwards', not b.q.sets() and b.q.s[P] == 'off', b.q.sets())
    b.end()


def refused_already_on(name):
    """it was turned on meanwhile: no PowerOn at all"""
    b = Bench(name, inp='tv')
    b.q.close_port()
    time.sleep(0.4)
    on, i = pair(b)
    time.sleep(1.0)
    b.q.on_at = time.monotonic()
    b.q.open_port()
    started(b, on, i, sends=0)


def refused_mixed(name):
    """refused, then the request lost, ERR, unanswered reads, the port closed again during the start"""
    b, on, i, t = refused(name, 1.0, boot=3.0)
    b.q.lose_on = 1
    wait_for(lambda: b.q.starting, 8)
    b.q.err_reads, b.q.lose_reads = 2, 1
    time.sleep(1.7)
    b.q.close_port()
    time.sleep(0.8)
    b.q.open_port()
    started(b, on, i, sends=2)


def refused_behind_input(name):
    """an input came first, without a connection: PowerOn behind it is not lost with it"""
    b = Bench(name, power='off')
    b.q.close_port()
    time.sleep(0.4)
    a, on, i = b.send('InputHDMI'), b.send('PowerOn'), b.send('InputHDMI')
    time.sleep(1.0)
    b.q.open_port()
    b.fails('the input before PowerOn', a, STANDBY)
    started(b, on, i)


def not_connected_on(name):
    """the first connection attempt works, and the Quad is on already: read, no PowerOn sent"""
    b = Bench(name, inp='tv')
    b.q.close_port()
    time.sleep(0.4)
    b.q.on_at = time.monotonic()
    b.q.open_port()
    started(b, *pair(b), sends=0)


# ---- 0.1.1, finding 1: an input alone, just after PowerOn worked or later

def after_on(name, **quad):
    b = Bench(name, power='off', **quad)
    b.ok('PowerOn', b.send('PowerOn'))
    return b, b.send('InputHDMI')


def input_done(b, i, inputs=1, sends=1):
    t = b.ok('the input', i, 9)
    sets = b.q.sets(I)
    b.check('input requests: %d' % inputs, len(sets) == inputs, sets)
    b.check('two fresh reads before the reply',
            len([x for x in b.q.log if x[1:3] == ('get', I) and x[0] < t]) >= 2, b.q.log)
    b.check('the Quad is on hdmi1', b.q.s[I] == 'hdmi1', b.q.s)
    b.check('state reported', wait_for(lambda: b.last().get('input') == 'Speler "HDMI"'), b.last())
    b.end(power_on=sends)


def input_drop(name):
    b, i = after_on(name)
    time.sleep(0.3)
    b.q.drop()
    input_done(b, i)
    b.check('1.0 s after power on', b.q.sets(I)[0][0] - b.q.on_at >= 1.0, b.q.sets(I))


def input_drop_refused(name):
    """dropped, and connections refused for 1.5 s"""
    b, i = after_on(name)
    time.sleep(0.3)
    b.q.close_port()
    time.sleep(1.5)
    b.q.open_port()
    input_done(b, i)


def input_err(name):
    b, i = after_on(name)
    b.q.err_reads = 1
    input_done(b, i)
    b.check('ERR was given', b.q.reads['ERR'] == 1, b.q.reads)


def input_drop_and_err(name):
    b, i = after_on(name)
    time.sleep(0.3)
    b.q.err_reads = 3
    b.q.drop()
    input_done(b, i)
    b.check('ERR was given', b.q.reads['ERR'] == 3, b.q.reads)


def input_worked_then_drop(name):
    """long on; the input took effect and the connection was lost before it could be read"""
    b = Bench(name, inp='tv')
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.s[I] == 'hdmi1')
    b.q.drop()
    input_done(b, i, sends=0)


def input_worked_with_err(name):
    """the input is answered ERR and took effect all the same: not sent again"""
    b = Bench(name, inp='tv')
    b.q.err_sets = 1
    input_done(b, b.send('InputHDMI'), sends=0)


def input_drop_not_kept(name):
    """it did not take effect before the drop: one retry, over both connections together"""
    b = Bench(name, inp='tv')
    b.q.ignore_inputs = 1
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.sets(I))
    time.sleep(0.05)
    b.q.drop()
    input_done(b, i, inputs=2, sends=0)


def input_drop_to_standby(name):
    """the Quad went off with the connection: refused, not sent again, not turned on"""
    b = Bench(name, inp='tv')
    b.q.ignore_inputs = 1
    i = b.send('InputHDMI')
    wait_for(lambda: b.q.sets(I))
    b.q.set(P, 'off', tell=False)
    b.q.drop()
    b.fails('the input', i, STANDBY)
    b.check('one input request, still off', len(b.q.sets(I)) == 1 and b.q.s[P] == 'off', b.q.sets())
    b.end()


def input_off_announced(name):
    """"off" arrives together with the read that said on: the input is not sent"""
    b = Bench(name, inp='tv')
    handle, n = b.q.handle, [1]

    def h(c, m):
        if n[0] and m['type'] == 'get' and m['feature'] == P:
            n[0] = 0
            b.q.s[P] = 'off'
            b.q.tx(c, {'feature': P, 'id': m['id'], 'type': 'result', 'value': 'on'},
                   {'feature': P, 'type': 'notify', 'value': 'off'})
            return
        handle(c, m)
    b.q.handle = h
    b.fails('the input', b.send('InputHDMI'), STANDBY)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end()


def input_err_always(name):
    b = Bench(name, inp='tv')
    b.q.err_reads = 10 ** 6
    t = time.monotonic()
    t_in = b.fails('the input', b.send('InputHDMI'), 'refused the status request')
    b.check('told within the 5 s the Hub listens', t_in - t < 5, t_in - t)
    b.check('no input request sent', not b.q.sets(I), b.q.sets(I))
    b.end()


# ---- 0.1.2: PowerOff goes on over a new connection, for 10 s in all, and reads before it sends again

def offs(b):
    return [x for x in b.q.sets(P) if x[3] == 'off']


def off_done(b, i, sends, t=None, within=None, timeout=12):
    """it worked, by a fresh read, with so many requests, and nothing follows"""
    t_off = b.ok('PowerOff', i, timeout)
    b.check('it is off', b.q.s[P] == 'off', b.q.s)
    b.check('a read before the reply', [x for x in b.q.log if x[1:3] == ('get', P) and x[4] == 'off' and x[0] < t_off], b.q.log)
    b.check('PowerOff sent: %d' % sends, len(offs(b)) == sends, offs(b))
    if within:
        b.check('within %.1f s' % within, t_off - t < within, t_off - t)
    b.check('reported off', wait_for(lambda: b.last().get('power') == 'off' and b.last()['input'] is None), b.last())
    time.sleep(1.7)
    b.check('nothing is sent afterwards', len(offs(b)) == sends and b.q.s[P] == 'off', offs(b))
    b.end()


def off_failed(b, i, why, t, lo, hi, most):
    t_off = b.fails('PowerOff', i, why, hi + 3)
    b.check('after %.1f to %.1f s' % (lo, hi), lo <= t_off - t <= hi, t_off - t)
    b.check('PowerOff sent at most %d times' % most, len(offs(b)) <= most, offs(b))
    at = [x[0] for x in offs(b)]
    b.check('1.5 s between them', all(y - x >= 1.5 for x, y in zip(at, at[1:])), at)
    return t_off


def closed(name, **quad):
    b = Bench(name, **quad)
    b.q.close_port()
    time.sleep(0.4)
    return b


def off_drop_before(name):
    """the connection is lost and the request with it"""
    b = Bench(name)
    b.q.lose_off = 1
    t = time.monotonic()
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.drop()
    off_done(b, i, 2, t, 2.2)


def off_drop_after(name):
    """finding B: it was carried out, and the connection is lost before that could be read"""
    b = Bench(name)
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.drop()
    off_done(b, i, 1)


def off_dead(name):
    """finding A: the connection died without a word"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    t = time.monotonic()
    off_done(b, b.send('PowerOff'), 1, t, 2.2)


def off_refused_once(name):
    b = closed(name)
    t = time.monotonic()
    i = b.send('PowerOff')
    time.sleep(0.1)
    b.q.open_port()
    off_done(b, i, 1, t, 1.5)


def off_already_not_connected(name):
    """turned off by another remote meanwhile: read, nothing sent"""
    b = closed(name)
    i = b.send('PowerOff')
    b.q.s[P] = 'off'
    time.sleep(0.6)
    b.q.open_port()
    off_done(b, i, 0)


def off_already_first_attempt(name):
    """the same, and the first connection attempt works"""
    b = closed(name)
    b.q.s[P] = 'off'
    b.q.open_port()
    off_done(b, b.send('PowerOff'), 0)


def off_after_slow_on(name):
    """PowerOff, PowerOn with a start of 11 s, PowerOff: the last one has its own 10 s when its turn comes"""
    b = Bench(name, power='off', boot=11.0)
    ids = [b.send(c) for c in ('PowerOff', 'PowerOn', 'PowerOff')]
    for x in ids:
        b.ok('each works', x, 15)
    b.check('off, on, off', [x[3] for x in b.q.sets(P)] == ['off', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets(P))
    b.end(power_on=1)


def off_already_connected(name):
    b = Bench(name, power='off')
    off_done(b, b.send('PowerOff'), 1)


def off_lost_ack(name):
    b = Bench(name)
    b.q.lose_off_ack = 1
    off_done(b, b.send('PowerOff'), 1)


def off_err_worked(name):
    """ERR, and it was carried out all the same"""
    b = Bench(name)
    b.q.err_off = 1
    off_done(b, b.send('PowerOff'), 1)


def off_nak_once(name):
    b = Bench(name)
    b.q.nak = 1
    off_done(b, b.send('PowerOff'), 2)


def off_err_reads(name):
    b = Bench(name)
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.err_reads = 4
    off_done(b, i, 1)


def off_lost_reads(name):
    b = Bench(name)
    i = b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.lose_reads = 4
    off_done(b, i, 1)


def off_nak_always(name):
    b = Bench(name)
    b.q.nak = 99
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'refused the command', t, 4.4, 4.95, 3)
    b.check('three requests', len(offs(b)) == 3, offs(b))
    b.end()


def off_ignored(name):
    """acknowledged each time, and it stays on: no success, told within the Hub's 5 s"""
    b = Bench(name)
    b.q.ignore_off = 99
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'did not turn off', t, 4.4, 4.95, 3)
    b.check('three requests', len(offs(b)) == 3, offs(b))
    b.check('reported on', wait_for(lambda: b.last()['power'] == 'on'), b.last())
    b.end()


def off_ignored_once(name):
    b = Bench(name)
    b.q.ignore_off = 1
    off_done(b, b.send('PowerOff'), 2)


def off_never_reachable(name):
    """10 s from the command, and nothing is carried out when the Quad is back"""
    b = closed(name)
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'did not answer', t, 9.9, 10.5, 0)
    b.q.open_port()
    b.check('back, and on', wait_for(lambda: b.last().get('power') == 'on', 12), b.last())
    time.sleep(1.0)
    b.check('nothing is carried out afterwards', not b.q.sets() and b.q.s[P] == 'on', b.q.sets())
    b.end()


def off_err_always(name):
    """every read is answered ERR: not known, so no success, and not sent again"""
    b = Bench(name)
    b.q.ignore_off = 99
    b.q.err_reads = 10 ** 6
    t = time.monotonic()
    off_failed(b, b.send('PowerOff'), 'did not answer', t, 9.9, 10.5, 1)
    b.end()


def off_many_drops(name):
    """finding 7: one time limit and three requests, over all connections together"""
    b = Bench(name)
    b.q.ignore_off = 99
    t = time.monotonic()
    i = b.send('PowerOff')

    def cut():
        if time.monotonic() - t < 11:
            b.q.drop()
            b.q.later(0.7, cut)
    b.q.later(0.3, cut)
    off_failed(b, i, 'did not', t, 4.4, 10.5, 3)
    time.sleep(1.0)
    b.check('no more requests afterwards', len(offs(b)) <= 3, offs(b))
    b.end()


def off_behind_on_drops(name):
    """finding 7 as it was found: behind PowerOn, with a connection that keeps dropping"""
    b = Bench(name, power='off', boot=0.5)
    on = b.send('PowerOn')
    time.sleep(0.2)
    off = b.send('PowerOff')
    b.q.ignore_off = 99
    t = time.monotonic()
    b.ok('PowerOn', on)

    def cut():
        if time.monotonic() - t < 14:
            b.q.drop()
            b.q.later(2.5, cut)
    b.q.later(2.0, cut)
    off_failed(b, off, 'did not', t, 4.4, 11.0, 3)
    b.end(power_on=1)


def off_mixed(name):
    """dead connection, refused, request lost, ERR, unanswered read"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    b.q.lose_off = 1
    i = b.send('PowerOff')
    time.sleep(0.5)
    b.q.close_port()
    time.sleep(1.0)
    b.q.err_reads, b.q.lose_reads = 2, 1
    b.q.open_port()
    off_done(b, i, 2)


def off_then_on_by_remote(name):
    """once it was read off the command is over: turned on again by another remote, it stays on"""
    b = Bench(name)
    b.ok('PowerOff', b.send('PowerOff'))
    b.q.start()
    b.check('on again', wait_for(lambda: b.q.s[P] == 'on'), b.q.s)
    b.q.drop()
    time.sleep(3.0)
    b.check('one PowerOff, still on', len(offs(b)) == 1 and b.q.s[P] == 'on', b.q.sets())
    b.check('reported on', wait_for(lambda: b.last()['power'] == 'on'), b.last())
    b.end()


def off_queue_on_first(name):
    """no connection: PowerOn, an input, then PowerOff. In that order, the input is cancelled"""
    b = closed(name, power='off')
    on, i = pair(b)
    off = b.send('PowerOff')
    b.fails('the input is cancelled', i, 'cancelled')
    time.sleep(1.0)
    b.q.open_port()
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    b.check('on, then off', [x[3] for x in b.q.sets(P)] == ['on', 'off'] and b.q.s[P] == 'off', b.q.sets())
    b.check('no input sent', not b.q.sets(I), b.q.sets(I))
    b.end(power_on=1)


def off_queue_off_first(name):
    """no connection: PowerOff, then PowerOn and an input. It ends on, on that input"""
    b = closed(name)
    off = b.send('PowerOff')
    on, i = pair(b)
    time.sleep(1.0)
    b.q.open_port()
    b.ok('PowerOff', off)
    started(b, on, i)


# the Hub listens 5 s for a reply; PowerOff can take 10 s

HUB_LISTENS = 5.0


def late(name, back=7.0):
    b = closed(name)
    t = time.monotonic()
    i = b.send('PowerOff')
    b.q.later(back, b.q.open_port)
    return b, i, t


def late_off(name):
    """done after the Hub stopped listening: one reply, one request, and the state says it"""
    b, i, t = late(name)
    time.sleep(HUB_LISTENS + 0.2)
    b.check('nothing claimed before it is known', not b.replies, b.replies)
    b.check('not available, and not called off or on', b.last()['available'] is False and b.last()['power'] == 'unknown', b.last())
    off_done(b, i, 1)
    b.check('later than the Hub listens', b.replies[i][0][0] - t > HUB_LISTENS, b.replies)


def late_off_sent_again(name):
    """the Hub or a person sends PowerOff again meanwhile: the second one reads first and sends nothing"""
    b, i, t = late(name)
    time.sleep(HUB_LISTENS + 1.0)
    j = b.send('PowerOff')
    b.ok('the second', j)
    off_done(b, i, 1)


def late_off_sent_again_quick(name):
    """the same without an outage: two at once are one request to the Quad"""
    b = Bench(name)
    i, j, k = b.send('PowerOff'), b.send('PowerOff'), b.send('PowerOff')
    b.ok('the second', j)
    b.ok('the third', k)
    off_done(b, i, 1)


def late_off_again_limit(name):
    """each has 10 s from when it came: they do not add up"""
    b = closed(name)
    t = time.monotonic()
    i = b.send('PowerOff')
    time.sleep(2.0)
    j = b.send('PowerOff')
    off_failed(b, i, 'did not answer', t, 9.9, 10.5, 0)
    t_j = b.fails('the second', j, 'did not answer', 5)
    b.check('10 s after it came', 9.9 <= t_j - t - 2.0 <= 10.5, t_j - t)
    b.q.open_port()
    b.check('back, and on', wait_for(lambda: b.last().get('power') == 'on', 12), b.last())
    b.check('nothing is carried out afterwards', not b.q.sets(), b.q.sets())
    b.end()


def late_off_then_activity(name):
    """an activity ended in an outage and the next one starts before PowerOff is through: the old PowerOff
    comes before its PowerOn, never after, and the new activity ends as it should"""
    b, i, t = late(name)
    time.sleep(HUB_LISTENS + 1.0)
    on, inp = pair(b)
    b.ok('PowerOff', i)
    b.ok('PowerOn', on, 12)
    b.ok('the input', inp, 12)
    b.check('off, then on', [x[3] for x in b.q.sets(P)] == ['off', 'on'], b.q.sets(P))
    time.sleep(1.5)
    b.check('it stays on, on hdmi1', b.q.s[P] == 'on' and b.q.s[I] == 'hdmi1', b.q.s)
    b.check('reported so', wait_for(lambda: b.last()['power'] == 'on' and b.last()['input'] == 'Speler "HDMI"'), b.last())
    b.end(power_on=1)


def late_off_then_off_again_after_on(name):
    """PowerOff, PowerOn, PowerOff: the last one is not taken for a repeat of the first"""
    b = closed(name)
    ids = [b.send(c) for c in ('PowerOff', 'PowerOn', 'PowerOff')]
    time.sleep(0.6)
    b.q.open_port()
    for x in ids:
        b.ok('each works', x, 10)
    b.check('off, on, off', [x[3] for x in b.q.sets(P)] == ['off', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets(P))
    b.end(power_on=1)


# finding 6: "off" is reported only when it was read

def notified_false_off(name):
    b = Bench(name)
    n = len(b.reports)
    t = time.monotonic()
    b.q.notify(P, 'off')
    b.check('power is read at once', wait_for(lambda: [x for x in b.q.log if x[1:3] == ('get', P) and x[0] >= t], 0.5), b.q.log)
    time.sleep(3.5)
    b.check('reported on all the time', all(r['power'] == 'on' and r['available'] for _, r in b.reports[n:]), b.reports[n:])
    b.check('and the input again', b.last()['input'] == 'Speler "HDMI"', b.last())
    b.check('nothing was sent', not b.q.sets(), b.q.sets())
    b.end()


def notified_real_off(name):
    b = Bench(name)
    time.sleep(1.2)
    t = time.monotonic()
    b.q.set(P, 'off')
    b.check('reported off', wait_for(lambda: b.last()['power'] == 'off'), b.last())
    b.check('at once', b.reports[-1][0] - t < 0.4, b.reports[-1][0] - t)
    b.end()


def notified_off_unread(name):
    """no read confirms or denies it: on, then unknown, never off; then the truth"""
    b = Bench(name)
    time.sleep(1.2)
    n = len(b.reports)
    b.q.err_reads = 10 ** 6
    b.q.notify(P, 'off')
    b.check('unknown after 3 s', wait_for(lambda: b.last()['power'] == 'unknown', 6), b.last())
    b.check('never off', all(r['power'] != 'off' for _, r in b.reports[n:]), b.reports[n:])
    b.q.err_reads = 0
    b.check('on again soon', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.last())
    b.end()


def notified_off_no_answer(name):
    """the same with no answer at all"""
    b = Bench(name)
    b.q.lose_reads = 2
    n = len(b.reports)
    b.q.notify(P, 'off')
    time.sleep(3.5)
    b.check('never off', all(r['power'] != 'off' for _, r in b.reports[n:]), b.reports[n:])
    b.check('on', wait_for(lambda: b.last()['power'] == 'on'), b.last())
    b.end()


def notified_false_off_then_input(name):
    b = Bench(name, inp='tv')
    b.q.notify(P, 'off')
    b.ok('InputHDMI', b.send('InputHDMI'))
    b.check('it works', b.q.s[I] == 'hdmi1' and len(b.q.sets(I)) == 1, b.q.sets(I))
    b.check('reported so', wait_for(lambda: b.last()['input'] == 'Speler "HDMI"' and b.last()['power'] == 'on'), b.last())
    b.end()


# ---- the "off" that is reported: read, and not in doubt since

FOREVER = 10 ** 6


def no_off(b, n, t, unknown=True):
    """nothing but unknown from report n on, and that within 3 s of t"""
    if unknown:
        b.check('unknown', wait_for(lambda: [1 for _, r in b.reports[n:] if r['power'] == 'unknown'], 5), b.reports[n:])
        at = [x for x, r in b.reports[n:] if r['power'] == 'unknown']
        b.check('within 3 s', at and at[0] - t <= 3.0, at and at[0] - t)
    b.check('never off', all(r['power'] != 'off' for _, r in b.reports[n:]), b.reports[n:])


def turned_on(name, **faults):
    """off as read, then another remote turns it on and the reads go wrong"""
    b = Bench(name, power='off')
    b.check('off at first', wait_for(lambda: b.last().get('power') == 'off'), b.last())
    time.sleep(0.3)
    for k, v in faults.items():
        setattr(b.q, k, v)
    n, t = len(b.reports), time.monotonic()
    b.q.set(P, 'on')
    return b, n, t


def stale_err(name):
    b, n, t = turned_on(name, err_reads=FOREVER)
    no_off(b, n, t)
    time.sleep(4)
    no_off(b, n, t)
    b.q.err_reads = 0
    b.check('on again soon after it can be read', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.last())
    b.end()


def stale_unanswered(name):
    b, n, t = turned_on(name, lose_reads=FOREVER)
    no_off(b, n, t)
    time.sleep(4)
    no_off(b, n, t)
    b.q.lose_reads = 0
    b.check('on again', wait_for(lambda: b.last()['power'] == 'on', 6), b.last())
    b.end()


def stale_err_once(name):
    """it took 14 s before the Hub knew"""
    b, n, t = turned_on(name, err_reads=1)
    b.check('on within 2.5 s', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.reports[n:])
    no_off(b, n, t, unknown=False)
    b.end()


def stale_mixed(name):
    """unanswered, ERR, a drop, ERR, then a read"""
    b, n, t = turned_on(name, lose_reads=1, err_reads=2)
    time.sleep(2.5)
    b.q.err_reads = 2
    b.q.drop()
    b.check('on', wait_for(lambda: b.last()['power'] == 'on', 20), b.last())
    no_off(b, n, t, unknown=False)
    b.end()


def stale_old_answer(name):
    """the read was asked before it went on and answered after that was notified: it says nothing"""
    b = Bench(name, power='off')
    wait_for(lambda: b.last().get('power') == 'off')
    time.sleep(1.3)
    b.q.old_answer, b.q.err_after_old = 1, FOREVER
    n, t = len(b.reports), time.monotonic()
    b.q.notify(P, 'off')  # makes it read
    no_off(b, n, t)
    b.q.err_reads = 0
    b.check('on', wait_for(lambda: b.last()['power'] == 'on', 2.5), b.last())
    b.end()


def stale_old_answer_power_off(name):
    """the same as the first read of a PowerOff: no success, it goes on and turns it off"""
    b = closed(name, power='off')
    b.q.old_answer = 1
    i = b.send('PowerOff')
    b.q.later(0.3, b.q.open_port)
    off_done(b, i, 1)


def stale_other_news(name):
    """a reply and a notification of something else make a report: not with the old off"""
    b, n, t = turned_on(name, err_reads=FOREVER)
    b.q.notify(V, 31)
    b.check('the reply', b.reply(b.send('VolumeUp'))[1] is False)
    b.check('reported at once', wait_for(lambda: len(b.reports) > n, 1.5), b.reports[n:])
    b.q.notify(V, 32)
    time.sleep(1.5)
    b.q.notify(V, 33)
    time.sleep(1.5)
    no_off(b, n, t)
    b.check('with the volume', b.last().get('volume') == 0.33, b.last())
    b.end()


def stale_power_off_ignored(name):
    """on, never read; PowerOff is acknowledged and ignored: failed, and off is not reported after it"""
    b, n, t = turned_on(name, err_reads=FOREVER, ignore_off=99)
    i = b.send('PowerOff')
    b.fails('PowerOff', i, 'did not answer', 12)
    time.sleep(2.5)
    no_off(b, n, t)
    b.check('it is on', b.q.s[P] == 'on')
    b.end()


def stale_power_off_works(name):
    """the same, and once it can be read it is off: success, and off is reported"""
    b, n, t = turned_on(name, err_reads=FOREVER)
    i = b.send('PowerOff')
    time.sleep(3.5)
    no_off(b, n, t)
    b.q.err_reads = 0
    off_done(b, i, 1)


def stale_read_fails(name):
    """off all the time, nothing notified: failed reads alone put it in doubt, a good one restores it"""
    b = Bench(name, power='off')
    wait_for(lambda: b.last().get('power') == 'off')
    time.sleep(0.3)
    b.q.err_reads = FOREVER
    n, t = len(b.reports), time.monotonic()
    b.q.notify(P, 'off')  # makes it read
    no_off(b, n, t)
    b.q.err_reads = 0
    b.check('off again', wait_for(lambda: b.last()['power'] == 'off', 2.5), b.last())
    b.end()


def stale_read_fails_once(name):
    """one ERR in standby: read again at once, and the Hub sees nothing of it"""
    b = Bench(name, power='off')
    wait_for(lambda: b.last().get('power') == 'off')
    time.sleep(1.3)
    b.q.err_reads = 1
    n = len(b.reports)
    b.q.notify(P, 'off')
    time.sleep(3)
    b.check('never unknown', all(r['power'] == 'off' for _, r in b.reports[n:]), b.reports[n:])
    b.check('read again', len([1 for x in b.q.trail if x[1] == 'read off']) >= 2, b.q.trail)
    b.end()


# ---- PowerOff and a full queue

def full(b, ids, cancelled, sent, power_on=0):
    """PowerOff behind them works, and each has one reply"""
    off = b.send('PowerOff')
    for x in cancelled:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    b.ok('PowerOff', off, 12)
    b.check('it is off', b.q.s[P] == 'off', b.q.s)
    b.check('PowerOff sent once', len(offs(b)) == 1, offs(b))
    time.sleep(1.5)
    b.check('all have a reply', len(b.replies) == len(ids) + 1, (len(ids) + 1, b.replies))
    b.check('sent', [x[2] for x in b.q.sets() if x[2] != P] == sent, b.q.sets())
    b.check('reported off', b.last()['power'] == 'off', b.last())
    b.end(power_on)


def full_starting(name):
    b = Bench(name, power='off', boot=3.0)
    on = b.send('PowerOn')
    time.sleep(0.2)
    ids = [b.send(c) for c in ['VolumeUp'] * 3 + ['InputHDMI'] + ['VolumeDown'] * 3]
    b.fails('no place for an eighth', b.send('VolumeUp'), 'too many')
    off = b.send('PowerOff')
    for x in ids:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    b.ok('PowerOn', on)
    b.ok('PowerOff', off)
    time.sleep(1.5)
    b.check('on, off, nothing else', [x[3] for x in b.q.sets()] == ['on', 'off'] and b.q.s[P] == 'off', b.q.sets())
    b.check('all have a reply', len(b.replies) == 10, b.replies)
    b.end(power_on=1)


def full_running(name):
    """it is on; the first is under way and its answer is outstanding"""
    b = Bench(name)
    b.q.lose_reads = 1
    ids = [b.send(c) for c in ['InputTV'] + ['VolumeUp'] * 7]
    full(b, ids, ids, [])


def full_standby(name):
    """the answer for the first, cancelled one says off: PowerOff does not fail with its "in standby" """
    b = Bench(name, power='off')
    b.q.slow_reads = 1
    ids = [b.send('InputTV') for _ in range(8)]
    full(b, ids, ids, [])


def full_after_set(name):
    """the first was sent: its late answer is not taken for one to PowerOff"""
    b = Bench(name)
    ids = [b.send('InputTV')] + [b.send('VolumeUp') for _ in range(7)]
    wait_for(lambda: b.q.sets(I))
    full(b, ids, ids, [I])


def full_not_connected(name):
    b = closed(name)
    ids = [b.send('InputHDMI') for _ in range(8)]
    b.q.later(1.0, b.q.open_port)
    full(b, ids, ids, [])


def full_dead(name):
    """a dead connection, a lost PowerOff and ERR besides"""
    b = Bench(name)
    b.q.dead.update(b.q.clients)
    ids = [b.send('InputTV')] + [b.send('InputTV') for _ in range(7)]
    b.q.err_reads = 2
    full(b, ids, ids, [])


def full_order(name):
    """what is not cancelled keeps its order, and what comes after PowerOff has a place"""
    b = Bench(name, power='off', boot=2.0)
    on = b.send('PowerOn')
    ids = [b.send('VolumeUp') for _ in range(7)]
    off, on2, i = b.send('PowerOff'), b.send('PowerOn'), b.send('InputHDMI')
    for x in ids:
        b.fails('cancelled', x, 'cancelled by PowerOff')
    for x in (on, off, on2, i):
        b.ok('each works', x, 12)
    b.check('on, off, on', [x[3] for x in b.q.sets(P)] == ['on', 'off', 'on'], b.q.sets())
    b.check('on hdmi1', b.q.s[P] == 'on' and b.q.s[I] == 'hdmi1', b.q.s)
    b.check('all have a reply', len(b.replies) == 11, b.replies)
    b.end(power_on=2)


def full_of_power(name):
    """eight that it does not cancel: refused with its one reply, and the eight stay"""
    b = closed(name)
    ids = [b.send(c) for c in ('PowerOff', 'PowerOn') * 4]
    b.fails('PowerOff', b.send('PowerOff'), 'too many')
    b.q.open_port()
    for x in ids:
        b.ok('each works', x, 14)
    b.check('in order', [x[3] for x in b.q.sets(P)] == ['off', 'on'] * 4, b.q.sets(P))
    b.end(power_on=4)


# ---- PowerOff behind PowerOff

def twice_slow_on(name):
    """behind a start of 11 s the time of the second is over before its turn: the first one's read is its result"""
    b = Bench(name, power='off', boot=11.0)
    on, x, i, y, z = [b.send(c) for c in ('PowerOn', 'PowerOff', 'VolumeUp', 'PowerOff', 'PowerOff')]
    b.fails('cancelled', i, 'cancelled')
    b.ok('PowerOn', on, 14)
    t = b.ok('the first', x)
    for k in (y, z):
        b.check('at the same time', abs(b.ok('the others', k) - t) < 0.1)
    time.sleep(1.7)
    b.check('PowerOff sent once', len(offs(b)) == 1 and b.q.s[P] == 'off', offs(b))
    b.end(power_on=1)


def twice_with_on_between(name):
    """on, off, on, off: the last is not done with what the first one read"""
    b = Bench(name, power='off', boot=2.0)
    ids = [b.send(c) for c in ('PowerOn', 'PowerOff', 'PowerOff', 'PowerOn', 'PowerOff')]
    t = [b.ok('each works', x, 12) for x in ids]
    b.check('on, off, on, off', [x[3] for x in b.q.sets(P)] == ['on', 'off', 'on', 'off'] and b.q.s[P] == 'off', b.q.sets(P))
    b.check('the last one later', t[4] - t[1] > 1.9, t)
    b.end(power_on=2)


def twice_first_fails(name):
    """the first gave up, so there is no result to use: the second does its own work"""
    b = Bench(name)
    b.q.ignore_off = 3
    x, y = b.send('PowerOff'), b.send('PowerOff')
    b.fails('the first', x, 'did not turn off')
    b.ok('the second', y)
    b.check('four requests', len(offs(b)) == 4 and b.q.s[P] == 'off', offs(b))
    b.end()


def twice_faults(name):
    """request lost, dropped, ERR and an unanswered read: both succeed with what one read said"""
    b = Bench(name)
    b.q.lose_off = 1
    x, y = b.send('PowerOff'), b.send('PowerOff')
    wait_for(lambda: offs(b))
    b.q.err_reads, b.q.lose_reads = 2, 1
    b.q.drop()
    b.ok('the second', y, 12)
    off_done(b, x, 2)


def twice_then_input(name):
    """an input behind both is refused in standby, not answered with their success"""
    b = Bench(name)
    x, y, i = b.send('PowerOff'), b.send('PowerOff'), b.send('InputTV')
    b.fails('the input', i, STANDBY)
    b.ok('the second', y)
    off_done(b, x, 1)


V012B = [stale_err, stale_unanswered, stale_err_once, stale_mixed, stale_old_answer, stale_old_answer_power_off,
         stale_other_news, stale_power_off_ignored, stale_power_off_works, stale_read_fails, stale_read_fails_once,
         full_starting, full_running, full_standby, full_after_set, full_not_connected, full_dead, full_order, full_of_power,
         twice_slow_on, twice_with_on_between, twice_first_fails, twice_faults, twice_then_input]
V012 = [off_drop_before, off_drop_after, off_dead, off_refused_once, off_already_not_connected, off_already_first_attempt,
        off_after_slow_on, off_already_connected,
        off_lost_ack, off_err_worked, off_nak_once, off_err_reads, off_lost_reads, off_nak_always, off_ignored,
        off_ignored_once, off_never_reachable, off_err_always, off_many_drops, off_behind_on_drops, off_mixed,
        off_then_on_by_remote, off_queue_on_first, off_queue_off_first, late_off, late_off_sent_again,
        late_off_sent_again_quick, late_off_again_limit, late_off_then_activity, late_off_then_off_again_after_on,
        notified_false_off, notified_real_off, notified_off_unread, notified_off_no_answer, notified_false_off_then_input]
V011 = [refused_once, refused_several, refused_late, refused_all, refused_already_on, refused_mixed, refused_behind_input, not_connected_on,
        input_drop, input_drop_refused, input_err, input_drop_and_err, input_worked_then_drop, input_worked_with_err,
        input_drop_not_kept, input_drop_to_standby, input_off_announced, input_err_always]
NEW = [start_drop, start_drop_refused, start_drop_settle, start_drop_input_sent, start_drop_input_lost, start_unanswered,
       start_err, start_err_input, start_lost_request, start_lost_ack, start_lost_ack_slow, start_dead, start_mixed,
       start_drop_power_off, start_drop_new_input, limit_gone, limit_silent, limit_err, limit_lost_requests]
ALL = [standby, standby_unnoticed, standby_after_ack, queued, queued_tv, queued_from_tv, queued_slow_start, queued_latest,
       never_on, power_on_refused, sony_remote, retry, retry_after_start, lost_answers, framing, volume, power_off,
       reconnect, unreachable, reports, slow_start] + NEW + V011 + V012 + V012B


def run(fn):
    try:
        fn(fn.__name__)
    except Exception:  # a scenario that breaks is a failure, not a silence
        err = traceback.format_exc()
        for b in benches.get(fn.__name__, []):
            try:
                b.cleanup()
            except Exception:
                err += traceback.format_exc()
        return fn.__name__, err
    return fn.__name__, None


def report_failure(name, err):
    """What run_host_tests.sh shows of a failed run: <work>/plugin.log, here with the failed scenarios only"""
    with open(os.path.join(WORK, 'plugin.log'), 'a') as f:
        f.write('=== %s\n' % name)
        for b in benches.get(name, []):
            f.write(''.join(ln + '\n' for ln in b.lines if ln.startswith('  FAIL')))
            f.write('--- its plugin log, the end\n%s\n' % b.log[-3000:])
        f.write(err or '')


benches = {}
_init = Bench.__init__


def _tracked(self, name, *a, **k):
    benches.setdefault(name, []).append(self)
    _init(self, name, *a, **k)


Bench.__init__ = _tracked
if __name__ == '__main__':
    os.makedirs(WORK, exist_ok=True)
    with open(os.path.join(WORK, 'plugin.log'), 'w') as f:
        f.write('test did not finish\n')  # taken out at the end
    todo = [f for f in ALL if not ONLY or f.__name__ in ONLY]
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(len(todo)) as pool:
        for name, err in pool.map(run, todo):
            if err or any(b.bad for b in benches.get(name, [])):
                report_failure(name, err)
            for b in benches.get(name, []):
                print('\n'.join(b.lines))
                bad += b.bad
            if err:
                print('  FAIL %s: %s' % (name, err.strip().splitlines()[-1]))
                bad += 1
    log = os.path.join(WORK, 'plugin.log')
    with open(log) as f:
        text = f.read().replace('test did not finish\n', '', 1)
    with open(log, 'w') as f:
        f.write(text or 'no failures\n')
    print('[+] all passed' if not bad else '[!] %d failed' % bad)
    sys.exit(1 if bad else 0)
