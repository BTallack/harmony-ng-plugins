"""Fake Samsung soundbar with the WAM API (HTTP and XML, port 56001 or 55001) for the host tests of
samsung-soundbar. The state is in attributes; set(name, value) changes it as the soundbar's own remote
would, with an event. Every request is in .calls as (time, method, {parameter: value}).
  silent   methods that get no answer (as an unsupported one)
  ng       methods that are refused
  readonly methods that answer nothing and change nothing, but were seen
  inputs   the values SetFunc takes; an unknown one gets no answer
  feature  what GetFeature says of each input: '111' yes, '000' no, '' an empty entry
  limits   {'eqbass': (-6, 6), ...}: a value outside changes nothing
  modes    the sound modes that the SOUND MODE key of its remote goes through: key()
  wifi_is  the name of the Wi-Fi input when it tells its input
  same_silent  SetFunc with the input it is on already gets no answer (seen on a HW-Q900T)
  asleep   so many presses only wake the display; held: an app on the TV holds the sound mode"""
import re, socket, threading, time, urllib.parse


class FakeWam:
    def __init__(self, port=56001, host='127.0.0.1', model='HW-Q90R'):
        self.port, self.host, self.model = port, host, model
        self.powerStatus, self.volume, self.mute, self.function, self.mode = 1, 9, False, 'optical', 'normal'
        self.soundMode, self.preset, self.eqbass, self.eqtreble, self.woofer, self.rear = 'adaptive sound', 0, 4, 5, 5, 0
        self.rear_connected, self.sleep, self.audioui, self.playstatus = True, ('off', 0), True, 'stop'
        self.version = 'HW-Q90RWWB-1012.6'
        self.inputs = {'optical', 'hdmi1', 'hdmi2', 'bt', 'wifi', 'arc', 'earc', 'avsource'}
        self.feature, self.hdmis = dict(avsource='111', wifidlna='111', bt='111', aux='000', hdmi='111', optical='111', coaxial='000', usb='000'), '2'
        self.arc_is = 'optical'      # what the soundbar calls the input when "arc" is set
        self.silent, self.ng, self.limits = {'SetSoundMode'}, set(), {}
        self.same_silent, self.wifi_is = False, 'wifi'
        self.other = None            # a message of another client, sent before the answer to a command
        self.delay, self.calls, self.events, self.open, self.conns, self.srv = 0, [], [], [], 0, None
        self.heads, self.tv_wait = [], 0.5
        self.modes, self.asleep, self.held, self.pressed, self.slow = ['standard', 'surround', 'game', 'adaptive sound'], 0, False, 0, 0
        self.start()

    # --- the network
    def start(self):
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((self.host, self.port))
        self.srv.listen(16)
        threading.Thread(target=self._accept, args=(self.srv,), daemon=True).start()

    def stop(self):
        """Off the network: connections end, new ones are refused"""
        if self.srv:
            self.srv.shutdown(socket.SHUT_RDWR)
            self.srv.close()
        self.srv = None
        self.drop()

    def drop(self):
        """Every open connection is closed"""
        for s in list(self.open):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def _accept(self, srv):
        while True:
            try:
                s, _ = srv.accept()
            except OSError:
                return
            self.conns += 1
            threading.Thread(target=self._serve, args=(s,), daemon=True).start()

    def _serve(self, s):
        self.open.append(s)
        try:
            f = s.makefile('rb')
            while True:
                line = f.readline().decode()
                if not line:
                    break
                head = ''
                while True:
                    h = f.readline().decode()
                    if h in ('\r\n', ''):
                        break
                    head += h
                if 'mobileUUID' in head:
                    self.heads.append(head)
                    self.events.append(s)
                ep, q = line.split(' ')[1].split('?cmd=')
                xml = urllib.parse.unquote(q)
                method = re.search('<name>(.*?)</name>', xml)[1]
                p = {n: v for n, v in re.findall(r'<p type="(?:dec|str)" name="(\w+)" val="(.*?)"/>', xml)}
                p.update(re.findall(r'<p type="cdata" name="(\w+)" val="empty"><!\[CDATA\[(.*?)\]\]></p>', xml))
                self.calls.append((time.time(), method, p, ep[1:]))
                time.sleep(self.delay)
                self.answer(s, method, p)
        except OSError:
            pass
        finally:
            for l in (self.open, self.events):
                if s in l:
                    l.remove(s)
            s.close()

    # --- messages
    def message(self, method, fields, ok=True, kind='UIC'):
        body = ('<?xml version="1.0" encoding="UTF-8"?><%s><method>%s</method><version>1.0</version><speakerip>127.0.0.1</speakerip>'
                '<user_identifier>x</user_identifier><response result="%s">%s</response></%s>' % (kind, method, 'ok' if ok else 'ng', fields, kind))
        return ('HTTP/1.1 200 OK\r\nServer: Samsung/1.0\r\nContent-Type: text/html\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s'
                % (len(body), body)).encode()

    def send(self, s, *messages):
        """To the connection that asked, and to the event connections"""
        for to in {id(x): x for x in ([s] if s else []) + list(self.events)}.values():
            for m in messages:
                try:
                    to.sendall(m[:40])      # in pieces, as a network does
                    to.sendall(m[40:])
                except OSError:
                    pass

    def state(self, method):
        """The message that answers Get<method> and tells of a change"""
        m = self.message
        return {
            'PowerStatus': lambda: m('PowerStatus', '<powerStatus>%d</powerStatus>' % self.powerStatus),
            'Volume': lambda: m('VolumeLevel', '<volume>%d</volume>' % self.volume),
            'Mute': lambda: m('MuteStatus', '<mute>%s</mute>' % ('on' if self.mute else 'off')),
            'Func': lambda: m('CurrentFunc', '<function>%s</function><submode></submode><connection>on</connection>' % self.function),
            'SpeakerStatus': lambda: m('SpeakerStatus', '<mode>%s</mode>' % self.mode),
            'SoundMode': lambda: m('SoundMode', '<soundMode>%s</soundMode>' % self.soundMode),
            'CurrentEQMode': lambda: m('CurrentEQMode', '<presetindex>%d</presetindex><presetname>X</presetname>' % self.preset),
            '7BandEQList': lambda: m('7BandEQList', '<listcount>3</listcount><presetlist>%s</presetlist>' % ''.join(
                '<preset index="%d"><presetindex>%d</presetindex><presetname>%s</presetname></preset>' % (i, i, n) for i, n in enumerate(('NONE', 'POP', 'JAZZ')))),
            'EQBass': lambda: m('EQBass', '<eqbass>%d</eqbass>' % self.eqbass),
            'EQTreble': lambda: m('EQTreble', '<eqtreble>%d</eqtreble>' % self.eqtreble),
            'WooferLevel': lambda: m('WooferLevel', '<level>%d</level><connection>on</connection>' % self.woofer),
            'RearLevel': lambda: m('RearLevel', '<level>%d</level><activate>on</activate><connection>%s</connection>'
                                   % (self.rear, 'on' if self.rear_connected else 'off')),
            'SleepTimer': lambda: m('SleepTime', '<sleepoption>%s</sleepoption><sleeptime>%d</sleeptime>' % self.sleep),
            'AudioUI': lambda: m('AudioUI', '<audioui>%s</audioui>' % ('on' if self.audioui else 'off')),
            'PlayStatus': lambda: m('PlayStatus', '<function>wifi</function><playstatus>%s</playstatus>' % self.playstatus, kind='CPM'),
            'SoftwareVersion': lambda: m('SoftwareVersion', '<version>%s</version><displayversion>x</displayversion>' % self.version),
            'MainInfo': lambda: m('MainInfo', '<spkmacaddr>AA:BB:CC:00:11:33</spkmacaddr><spkmodelname>%s</spkmodelname>' % self.model),
            'Feature': lambda: m('Feature', '<arc>1</arc><din>1</din><numofhdmi>%s</numofhdmi><inputmode>%s</inputmode>' % (self.hdmis, ''.join(
                '<input func="%s"><notav>%s</notav><av>%s</av></input>' % (k, v, v) for k, v in self.feature.items()))),
            'SpkName': lambda: m('SpkName', '<spkname><![CDATA[Living & <room>]]></spkname>'),
        }.get(method, lambda: None)()

    def set(self, name, value, event):
        """Its own remote changed something"""
        setattr(self, name, value)
        self.send(None, self.state(event))

    def key(self):
        """SOUND MODE on its remote"""
        self.pressed += 1
        if self.asleep:
            self.asleep -= 1
        elif not self.held:
            time.sleep(self.slow)
            self.set('soundMode', self.modes[(self.modes.index(self.soundMode) + 1) % len(self.modes)], 'SoundMode')

    def answer(self, s, method, p):
        if method in self.silent:
            return
        if method in self.ng:
            return self.send(s, self.message('X', '<errCode>1</errCode>', ok=False))
        if method.startswith('Get'):
            a = self.state(method[3:])
            if a:
                try:
                    s.sendall(a)
                    if method == 'GetMainInfo':     # it sends a second one on its own (seen on a HW-Q90R)
                        s.sendall(self.message('RequestDeviceInfo', ''))
                except OSError:
                    pass
            return
        first = [self.other] if self.other else []
        self.other = None

        def level(name, value, key):
            lo, hi = self.limits.get(key, (-99, 99))
            if lo <= value <= hi:
                setattr(self, name, value)
                return True
            return False
        if method == 'SetPowerStatus':
            self.powerStatus = int(p['powerstatus'])
            self.send(s, *first, self.state('PowerStatus'))
        elif method == 'SetVolume':
            self.volume = int(p['volume'])
            self.send(s, *first, self.state('Volume'))
        elif method == 'SetMute':
            self.mute = p['mute'] == 'on'
            self.send(s, *first, self.state('Mute'))
        elif method == 'SetFunc':
            f = p['function']
            if f not in self.inputs or (f == 'wifi' and p.get('submode') != 'dlna'):    # seen on a HW-Q90R
                return
            if f == 'avsource':
                time.sleep(self.tv_wait)
                self.mode = 'hdmitvspeaker'
                return self.send(s, self.state('SpeakerStatus'))
            if f == 'earc' and self.function in ('optical', 'earc'):
                return
            if f == self.function and self.same_silent:
                return
            self.function = {'arc': self.arc_is, 'wifi': self.wifi_is}.get(f, f)
            back, self.mode = self.mode != 'normal', 'normal'
            self.send(s, self.state('Func'), *([self.state('SpeakerStatus')] if back else []))
        elif method == 'Set7bandEQMode':
            self.preset = int(p['presetindex'])
            if not self.held:
                self.soundMode = 'standard'
            self.send(s, self.state('SoundMode'), self.message('EQMenu', '<eqmenu>usereq</eqmenu>'), self.message('7bandEQMode', ''))
        elif method in ('SetEQBass', 'SetEQTreble'):
            n = method[3:].lower()
            if level(n, int(p[n]), n):
                self.send(s, self.message('EQMenu', '<eqmenu>tone</eqmenu>'), self.state(method[3:]))
        elif method == 'SetWooferLevel':
            if level('woofer', int(p['wooferlevel']), 'woofer'):
                self.send(s, self.state('WooferLevel'))
        elif method == 'SetRearLevel' and p.get('activate') == 'on':
            if level('rear', int(p['level']), 'rear'):
                self.send(s, self.state('RearLevel'))
        elif method == 'SetSleepTimer':
            self.sleep = (p['option'], int(p['sleeptime']))
            self.send(s, self.state('SleepTimer'))
        elif method == 'SetAudioUI':
            self.audioui = p['audioui'] == 'on'
            self.send(s, self.state('AudioUI'))
        elif method == 'SetSoundMode' and not self.held:
            self.soundMode = p['soundmode']
            self.send(s, self.state('SoundMode'))
        elif method in ('SetPlaybackControl', 'SetAutoUpdate', 'SetSpkName'):
            self.send(s, self.message('Done', '', kind='CPM' if method == 'SetPlaybackControl' else 'UIC'))

    def methods(self, since=0):
        return [m for t, m, _, _ in list(self.calls) if t > since]

    def sets(self, since=0):
        return [(m, p) for t, m, p, _ in list(self.calls) if t > since and p]
