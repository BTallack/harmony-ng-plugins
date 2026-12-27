#!/usr/bin/env python3
"""lg-webos against a fake webOS TV: wss on 127.0.0.1:3001 (register with prompt and client
key, signed manifest refused by "new firmware", pointer socket). Usage: test_fake_lg.py <bin> <work>"""
import json, os, queue, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
KEY = 'c0ffee-key-1234'


class TV:
    reject_signed = True   # newer firmware: the signed manifest is refused
    deny = False
    pending = []
    registers = []         # register payloads seen
    reqs = queue.Queue()   # (uri, payload) of SSAP requests
    app = 'com.webos.app.hdmi1'  # what the screen shows
    ignore_switches = 0    # switchInput requests accepted without effect (a starting TV)
    silent = False         # registration unanswered (a starting TV)
    switches = []
    buttons = queue.Queue()
    power = ('Active', None)  # getPowerState (state, processing); None: an older TV without it

    @staticmethod
    def get(q, timeout=2.0):
        try:
            return q.get(timeout=timeout)
        except queue.Empty:
            return None


def on_text(c, text):
    if c.path.endswith('netinput.pointer.sock'):
        lines = dict(l.split(':', 1) for l in text.strip().split('\n') if ':' in l)
        TV.buttons.put(lines.get('name'))
        return
    m = json.loads(text)
    if m['type'] == 'register':
        pl = m['payload']
        TV.registers.append(pl)
        if TV.silent:
            return
        if TV.reject_signed and 'signatures' in pl['manifest']:
            c.send({'type': 'error', 'id': m['id'], 'error': '403 signature rejected'})
        elif pl.get('client-key') == KEY:
            c.send({'type': 'registered', 'id': m['id'], 'payload': {'client-key': KEY}})
        elif TV.deny:
            c.send({'type': 'error', 'id': m['id'], 'error': '403 cancelled'})
        else:
            c.send({'type': 'response', 'id': m['id'], 'payload': {'pairingType': 'PROMPT', 'returnValue': True}})
            TV.pending.append((c, m['id']))
    elif m['type'] == 'request':
        uri = m['uri']
        if uri.endswith('getPointerInputSocket'):
            c.send({'type': 'response', 'id': m['id'], 'payload': {
                'returnValue': True, 'socketPath': 'wss://192.168.99.99:3001/resources/abc/netinput.pointer.sock'}})
        else:
            uri = m['uri']
            if uri.endswith('getPowerState'):
                if TV.power is None:
                    c.send({'type': 'error', 'id': m['id'], 'error': '404 no such service or method'})
                    return
                pl = {'returnValue': True, 'state': TV.power[0]}
                if TV.power[1]:
                    pl['processing'] = TV.power[1]
                c.send({'type': 'response', 'id': m['id'], 'payload': pl})
                return
            if uri.endswith('getForegroundAppInfo'):
                c.send({'type': 'response', 'id': m['id'], 'payload': {'returnValue': True, 'appId': TV.app}})
                return
            if uri.endswith('tv/switchInput'):
                n = m['payload']['inputId'][-1]
                TV.switches.append(m['payload']['inputId'])
                if TV.ignore_switches:
                    TV.ignore_switches -= 1
                else:
                    TV.app = 'com.webos.app.hdmi' + n
                c.send({'type': 'response', 'id': m['id'], 'payload': {'returnValue': True}})
            TV.reqs.put((uri, m.get('payload')))
            c.send({'type': 'response', 'id': m['id'], 'payload': {'returnValue': True}})


def accept():
    for c, i in TV.pending:
        c.send({'type': 'registered', 'id': i, 'payload': {'client-key': KEY}})
    TV.pending.clear()


srv = FakeWsServer(3001, WORK, tls=True, on_text=on_text)
p = Plugin(BIN, WORK, 'lg-webos')
cfg = {'host': '127.0.0.1', 'mac': '00:11:22:33:44:55'}

try:
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', timeout_s=20)
    wait_for(lambda: TV.pending, 4)
    check('register: signed manifest refused, unsigned sent',
          len(TV.registers) == 2 and 'signatures' in TV.registers[0]['manifest']
          and 'signatures' not in TV.registers[1]['manifest']
          and 'CONTROL_INPUT_TEXT' in TV.registers[1]['manifest']['permissions'])
    check('register: no client key before pairing', 'client-key' not in TV.registers[1])
    check('pairing: no answer before Accept', p.status(0.3) is None)
    accept()
    st = p.status()
    check('pairing: done after Accept', st and st['ok'] and st['stage'] == 'done')
    check('pairing: client key saved', open(os.path.join(p.data, 'key-127.0.0.1')).read().strip() == KEY)

    p.send('Home', config=cfg)
    check('Home -> pointer button HOME (pointer socket on the TV address)', TV.get(TV.buttons) == 'HOME')
    p.send('Select', 'press', config=cfg)
    p.send('Select', 'repeat', config=cfg)
    p.send('Select', 'release', config=cfg)
    check('held Select -> one ENTER', TV.get(TV.buttons) == 'ENTER' and TV.get(TV.buttons, 0.5) is None)
    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('VolumeUp', a, config=cfg)
    got = [TV.get(TV.buttons) for _ in range(3)]
    check('held VolumeUp -> VOLUMEUP on press and each repeat', got == ['VOLUMEUP'] * 3)

    p.send('Volume', value=27, config=cfg)
    check('Volume 27 -> audio/setVolume', TV.get(TV.reqs) == ('ssap://audio/setVolume', {'volume': 27}))
    p.send('HDMI 2', config=cfg)
    check('HDMI 2 -> tv/switchInput HDMI_2', TV.get(TV.reqs) == ('ssap://tv/switchInput', {'inputId': 'HDMI_2'}))
    check('input confirmed by reading it back', wait_for(lambda: p.logged('is on HDMI 2'), 12))

    del TV.switches[:]
    TV.ignore_switches = 2
    p.send('HDMI 3', config=cfg)
    check('switch without effect is sent again until the TV shows the input',
          wait_for(lambda: p.logged('is on HDMI 3'), 10) and TV.switches == ['HDMI_3'] * 3)
    while TV.get(TV.reqs, 0.2):
        pass

    del TV.switches[:]
    TV.silent = True
    for c in srv.open_conns():
        c.close()
    time.sleep(0.3)
    p.send('HDMI 4', config=cfg)
    time.sleep(4)
    check('TV still starting: nothing switched yet', TV.switches == [])
    TV.silent = False
    check('switched once the TV takes requests', wait_for(lambda: p.logged('is on HDMI 4'), 15))
    while TV.get(TV.reqs, 0.2):
        pass

    TV.silent = True
    for c in srv.open_conns():
        c.close()
    time.sleep(0.3)
    p.send('HDMI 1', config=cfg)
    time.sleep(0.5)
    p.send('PowerOff', config=cfg)
    check('PowerOff drops the wanted input', wait_for(lambda: p.logged('no longer wanted'), 15))
    TV.silent = False
    p.send('Disconnect', config=cfg)
    # commands are handled in order: once the marker arrives, nothing older is still on its way
    p.send('toast:sync', config=cfg)
    check('TV takes requests again', wait_for(lambda: any('createToast' in u for u, _ in list(TV.reqs.queue)), 15))
    while TV.get(TV.reqs, 0.5):
        pass
    p.send('app:youtube', 'press', config=cfg)
    p.send('app:youtube', 'release', config=cfg)
    check('app:youtube -> launch youtube.leanback.v4 once',
          TV.get(TV.reqs) == ('ssap://system.launcher/launch', {'id': 'youtube.leanback.v4'}) and TV.get(TV.reqs, 0.5) is None)
    p.send('text:a "b"', config=cfg)
    check('text -> ime/insertText', TV.get(TV.reqs) == ('ssap://com.webos.service.ime/insertText', {'text': 'a "b"', 'replace': 0}))
    p.send('ssap:audio/setMute {"mute":true}', config=cfg)
    check('ssap: passthrough with payload', TV.get(TV.reqs) == ('ssap://audio/setMute', {'mute': True}))
    p.send('PowerOff', config=cfg)
    check('PowerOff -> system/turnOff', TV.get(TV.reqs) == ('ssap://system/turnOff', None))

    p.send('Disconnect', config=cfg)
    check('Disconnect closes both sockets', wait_for(lambda: not srv.open_conns()))
    n = len(TV.registers)
    p.send('Connect', config=cfg)
    check('Connect registers with the saved key, no prompt',
          wait_for(lambda: len(srv.open_conns()) >= 1) and TV.registers[-1].get('client-key') == KEY
          and not TV.pending and len(TV.registers) == n + 1)

    for c in srv.open_conns():
        c.close()
    time.sleep(0.3)
    p.send('Back', config=cfg)
    check('TV closed the connections -> next button reconnects', TV.get(TV.buttons, 4) == 'BACK')

    def wols():
        with open(p.log_path) as f:
            return f.read().count('Wake-on-LAN sent to 00:11:22:33:44:55')

    def power(cmd, state):
        """cmd on a TV in that power state: (SSAP requests it got, Wake-on-LAN sent)"""
        TV.power = state
        n = wols()
        p.send(cmd, config=cfg)
        p.send('toast:sync', config=cfg)  # handled in order: once it arrives, cmd is done
        got = []
        while True:
            r = TV.get(TV.reqs, 6)
            if r is None or 'createToast' in r[0]:
                break
            got.append(r)
        return got, wols() > n

    check('PowerToggle on a TV in standby that still answers -> Wake-on-LAN, no turnOff',
          power('PowerToggle', ('Active Standby', None)) == ([], True))
    check('PowerOn on a TV in standby that still answers -> Wake-on-LAN',
          power('PowerOn', ('Active Standby', None)) == ([], True))
    check('PowerToggle on a TV on its way to standby -> Wake-on-LAN',
          power('PowerToggle', ('Active', 'Request Active Standby')) == ([], True))
    check('PowerToggle on a TV that is on -> system/turnOff',
          power('PowerToggle', ('Active', None)) == ([('ssap://system/turnOff', None)], False))
    check('PowerOn on a TV that is on -> nothing',
          power('PowerOn', ('Active', None)) == ([], False))
    screen_on = [('ssap://com.webos.service.tvpower/power/turnOnScreen', None)]
    check('PowerOn on a TV with its screen off -> turnOnScreen',
          power('PowerOn', ('Screen Off', None)) == (screen_on, False))
    check('PowerToggle on a TV with its screen off -> turnOnScreen',
          power('PowerToggle', ('Screen Off', None)) == (screen_on, False))
    check('PowerToggle on a TV without getPowerState -> system/turnOff',
          power('PowerToggle', None) == ([('ssap://system/turnOff', None)], False))
    TV.power = ('Active', None)

    off = dict(cfg, host='127.0.0.2')
    p.send('PowerOn', config=off)
    check('PowerOn on a TV off the network -> Wake-on-LAN',
          wait_for(lambda: p.logged('Wake-on-LAN sent to 00:11:22:33:44:55'), 8))

    TV.deny = True
    os.unlink(os.path.join(p.data, 'key-127.0.0.1'))
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', timeout_s=20)
    st = p.status()
    check('pairing declined on the TV -> error', st and not st['ok'] and st['stage'] == 'error')
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
print('lg-webos fake TV: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
