#!/usr/bin/env python3
"""samsung-tv: input, app, volume and mute in the state reports, and the volume commands, against
fake_tv.py. Built with short times, see scripts/run_host_tests.sh. Usage: test_state.py <binary> <work dir>"""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_tv import FakeHub, FakeTv, HOST, NO_METHOD, REFUSED, Remote, state_of, wait_for  # noqa: E402
from fake_upnp import FakeUpnp  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
key = lambda name, cmd: {'name': name, 'keyCode': 'PLUGIN:samsung-tv:' + cmd}


def device(i, inputs=None, commands=(), **config):
    d = {'id': i, 'plugin': 'samsung-tv', 'stateSource': 'plugin', 'config': dict({'host': HOST, 'port': 8002}, **config),
         'commands': [key('Home', 'Home')] + list(commands)}
    if inputs is not None:
        d['inputs'] = inputs
    return d


named = device('1', [{'name': 'Shield', 'command': 'Watch "Shield"'}, {'name': 'HDMI 2'}, {'name': 'Antenna', 'command': 'InputTv'},
                     {'name': 'Console', 'command': 'Console'}],
               [key('Watch "Shield"', 'HDMI 1'), {'name': 'HDMI 2', 'transport': 'ir', 'keyCode': 'G:x:3'}, {'name': 'InputTv', 'keyCode': 'G:y:3'},
                key('Console', 'input:HDMI3'), {'name': 'Macro', 'transport': 'macro', 'macroSteps': [{'type': 'command', 'command': 'Home'}]}])
hub = FakeHub(WORK, [named, device('2')])
tv = FakeTv(WORK, upnp=True)
p = Plugin(BIN, WORK, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path})
send = Remote(p, hub)
caps = lambda: open(os.path.join(p.data, 'caps-' + HOST)).read()


def now(dev='1', **want):
    """The last report about the device has these values, soon"""
    return wait_for(lambda: hub.reports and all(hub.reports[-1][1].get(dev, {}).get(k) == v for k, v in want.items()), 5)


def last(dev='1'):
    return hub.reports[-1][1].get(dev)


try:
    for _ in range(2):
        p.clear_status()
        p.send('pair', 'start_pair', host=HOST, port=8002, timeout_s=20)
        st = p.status()
    check('paired: volume found', st['ok'] and 'volume' in st['message'] and 'upnp 9197/upnp/control/RenderingControl1' in caps())

    # ---- inputs
    check('input: the name of the Hub, for a plugin command', now(power='on', input='Shield', app=None))
    check('volume and mute', now(volume=0.09, muted=False))
    check('a device without a list: the plugin\'s own name', now('2', input='HDMI 1'))
    tv.input = 'HDMI2'
    check('changed on the TV: seen. An infrared command counts by its name', now(input='HDMI 2'))
    tv.input = 'TV'
    check('"InputTv" too', now(input='Antenna'))
    tv.input = 'HDMI4'
    check('an input that is not in the list: unknown', now(input=None) and now('2', input='HDMI 4'))
    r, t = send('HDMI 3'), time.time()
    check('HDMI 3 selected here', r is True and now(input='Console'))
    check('no report gave the old one after it', not [s for at, s in hub.reports if at > t and s['2']['input'] == 'HDMI 4'])
    tv.app = 'Netflix'
    check('an app is on the screen: no input', now(app='Netflix', input=None) and now('2', input=None))
    tv.app = 'unknown'
    check('and again after it', now(app=None, input='Console'))
    p.send('KEY_SOURCE', config=send.cfg)
    t = time.time()
    check('a key that may change the input: read soon', wait_for(lambda: 'getTVStates' in tv.ipc.methods(t), 0.9) and now(input='Console'))

    # ---- volume
    t = time.time()
    check('Volume 23 over UPnP', send('Volume', value=23) is True and tv.volume == 23 and ('SetVolume', 23) in tv.upnp.actions(t))
    check('and reported', now(volume=0.23))
    check('Volume 101: refused', isinstance(send('Volume', value=101), str) and tv.volume == 23)
    check('MuteOn, MuteOff', send('MuteOn') is True and tv.mute and now(muted=True) and send('MuteOff') is True and not tv.mute and now(muted=False))
    t = time.time()
    tv.speaker = 'External'
    check('external speaker: seen', wait_for(lambda: len([m for m in tv.ipc.methods(t) if m == 'getTVStates']) > 1, 5))
    t = time.time()
    check('Volume 30 is set, and reported', send('Volume', value=30) is True and tv.volume == 30 and now(volume=0.3, muted=False, input='Console'))
    check('MuteOn, MuteOff too', send('MuteOn') is True and tv.mute and now(volume=0.3, muted=True) and send('MuteOff') is True and not tv.mute and now(muted=False))
    tv.volume = 32
    check('a new value of the TV: seen', now(volume=0.32, muted=False))
    check('never unknown meanwhile', not [s for at, s in hub.reports if at > t and None in (s['1']['volume'], s['1']['muted'])])
    tv.volume = 30
    tv.speaker = 'Internal'
    check('the speakers of the TV again: the same', now(volume=0.3, muted=False))

    # ---- the volume of a linked device, for an external speaker
    named['linkedDevices'] = ['7', '9', '2']
    hub.states = [state_of('5', 0.77, True), state_of('7', 0.41, True), state_of('9'), state_of('2', 0.66, True)]
    check('the list of states is read', wait_for(lambda: hub.states_asked > 1, 3))
    time.sleep(1.5)
    check('the speakers of the TV: its own volume, also when linked', now(volume=0.3, muted=False))
    t = time.time()
    tv.speaker = 'External'
    check('external speaker, one linked device with a volume: that one', now(volume=0.41, muted=True, input='Console'))
    check('a device that is not linked: the TV\'s own', now('2', volume=0.3, muted=False))
    hub.states[1] = state_of('7', 1, None)
    check('100 %, and a mute it does not know', now(volume=1.0, muted=None))
    hub.states[1] = state_of('7', 0, False)
    check('0 %', now(volume=0.0, muted=False))
    hub.states[2] = state_of('9', 0.2, False)
    check('two of them with a volume: the TV\'s own', now(volume=0.3, muted=False))
    hub.states[1] = state_of('7', 0.41, True, available=False)
    check('one of them is not available: the other', now(volume=0.2, muted=False))
    hub.states = hub.states[:2]
    check('none reports a volume: the TV\'s own', now(volume=0.3, muted=False))
    hub.states[1] = state_of('7', 0.55, True)
    check('it does again', now(volume=0.55, muted=True))
    del named['linkedDevices']
    check('the link is gone: the TV\'s own', now(volume=0.3, muted=False))
    named['linkedDevices'] = ['7']
    check('linked again', now(volume=0.55, muted=True))
    check('Volume still goes to the TV', send('Volume', value=30) is True and tv.volume == 30)
    tv.speaker = 'Internal'
    check('the speakers of the TV again: its own', now(volume=0.3, muted=False))
    del named['linkedDevices']
    tv.volume = 150
    check('a volume that is none: unknown', now(volume=None, power='on'))
    tv.volume = 30
    tv.app = 'Ä' * 20 + '\n'
    check('the name of an app is cut between characters', now(app='Ä' * 16))
    tv.app = 'A' + 'Ä' * 20
    check('at any place', now(app='A' + 'Ä' * 15))
    tv.app = 'unknown'
    check('and gone', now(app=None, volume=0.3))
    was = caps()
    tv.page_cut = True
    time.sleep(2)
    tv.page_cut = False
    check('a page in two parts, cut in the model name: the same TV', caps() == was and not p.logged('another TV'))

    # ---- nothing is read while a key is held
    p.send('Right', 'press', config=send.cfg)
    time.sleep(0.3)
    t = time.time()
    for _ in range(12):
        p.send('Right', 'repeat', config=send.cfg)
        time.sleep(0.2)
    check('no read while a key is held', tv.ipc.methods(t) == [] and tv.upnp.actions(t) == [])
    p.send('Right', 'release', config=send.cfg)
    check('but after it', wait_for(lambda: 'getTVStates' in tv.ipc.methods(t) and tv.upnp.actions(t), 3))

    # ---- standby
    tv.power = 'standby'
    check('standby: nothing known but off', now(power='off', input=None, volume=None, muted=None, app=None))
    t = time.time()
    time.sleep(2)
    check('and nothing asked', tv.ipc.methods(t) == [] and tv.upnp.actions(t) == [])
    tv.power = 'on'
    check('on again: all back', now(power='on', input='Console', volume=0.3))

    # ---- UPnP is gone: IP Control
    tv.upnp.stop()
    tv.volume = 31
    check('no UPnP: the volume of IP Control', now(volume=0.31))
    check('Volume and MuteOn over IP Control', send('Volume', value=12) is True and tv.volume == 12 and send('MuteOn') is True and tv.mute)
    check('and reported', now(volume=0.12, muted=True))
    unmuted = lambda: [s for at, s in hub.reports if at > t and s['1']['muted'] is False]
    t = time.time()
    tv.speaker = 'External'
    check('external speaker: the volume stays, the mute of IP Control does not count', now(volume=0.12, muted=None) and not unmuted())
    named['linkedDevices'] = ['7']
    check('with a linked device: its volume and mute', now(volume=0.55, muted=True))
    del named['linkedDevices']
    check('and without it', now(volume=0.12, muted=None))
    tv.speaker = 'Internal'
    check('and back', now(volume=0.12, muted=True))
    tv.states_speaker = False
    time.sleep(1.3)  # a change is reported at once only when the last report is older than 1.1 s
    t = time.time()
    tv.speaker = 'External'
    check('a TV that names the speaker only on its own: the same', now(volume=0.12, muted=None) and not unmuted())
    tv.speaker = 'Internal'
    check('and back again', now(volume=0.12, muted=True) and not unmuted())
    tv.states_speaker = True
    # it moved: found by a search
    tv.upnp = FakeUpnp(tv, 9200, 19900, '/other/desc.xml')
    tv.upnp.control = 'http://10.1.2.3:9200/rc/control'
    tv.upnp.others = [('127.0.0.2', 9201, '/dmr')]
    time.sleep(2.2)
    check('UPnP on another port: found by a search', send('Volume', value=14) is True and tv.upnp.actions()[-1] == ('SetVolume', 14) and 'upnp 9200/rc/control' in caps())
    tv.upnp.fail = True
    check('UPnP refuses: IP Control', send('Volume', value=15) is True and tv.volume == 15)
    tv.upnp.fail = False

    # ---- functions the TV does not have
    tv.no['getTVStates'] = REFUSED
    check('getTVStates refused three times: not asked again', wait_for(lambda: 'getTVStates n' in caps(), 12))
    tv.input = 'HDMI1'
    check('the input is read alone instead', now(input='Shield'))
    tv.no['directAccessControl'] = NO_METHOD
    check('no word about apps: the input is not certain', now(input=None))
    tv.no.clear()

    # ---- a TV without PowerState
    tv.power_state = False
    check('no PowerState: powerControl says on', now(power='on'))
    tv.power = 'standby'
    check('and off', now(power='off', input=None))
    tv.power = 'on'
    tv.power_state = True

    # ---- without IP Control
    tv.speaker = 'External'
    hub.devices[0]['linkedDevices'] = ['7']
    check('a linked device', now(volume=0.55, muted=True))
    hub.devices = [dict(device('1', ip_control=False), linkedDevices=['7'])]
    send.cfg['ip_control'] = False
    check('IP Control off: volume only, the TV\'s own, because its speaker is not known', now(power='on', input=None, app=None, volume=0.15))
    time.sleep(0.3)
    t = time.time()
    time.sleep(2)
    check('and it is not asked', tv.ipc.methods(t) == [])
    hub.devices = [dict(device('1'), linkedDevices=['7'])]
    check('on again', now(volume=0.55))
    tv.ipc.tokens.clear()
    check('the TV rejects the token: its own volume, because its speaker is not known', now(power='on', volume=0.15))
    hub.devices = [dict(device('1', ip_control=False), linkedDevices=['7'])]
    time.sleep(1.5)
    tv.remote_off()
    tv.mute = False
    check('no remote connection: VolumeUp, VolumeDown, VolumeMute over UPnP', send('VolumeUp') is True and tv.volume == 16 and send('VolumeDown') is True
          and tv.volume == 15 and send('VolumeMute') is True and tv.mute)
    check('right requests only', 'WRONG' not in [a for a, v in tv.upnp.actions()] and tv.ipc.most == 1)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)
if failures:
    print(last())
print('samsung-tv state: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
