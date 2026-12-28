#!/usr/bin/env python3
"""samsung-tv: events of the Hub, against fake_tv.py. Built with the real times but slow polls, see
scripts/run_host_tests.sh. Usage: test_events.py <binary> <work dir>"""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_tv import FakeHub, FakeTv, HOST, hub_event, Remote, state_of, wait_for  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
device = lambda i: {'id': i, 'plugin': 'samsung-tv', 'stateSource': 'plugin', 'config': {'host': HOST, 'port': 8002}, 'commands': []}
hub = FakeHub(WORK, [dict(device('1'), linkedDevices=[])])
tv = FakeTv(WORK, upnp=True)
p = Plugin(BIN, WORK, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path})
send = Remote(p, hub)
ir = lambda device='1', action='tap', **d: hub_event(p, 'command_sent', device=device, transport='ir', action=action, **d)


def now(wait=5, dev='1', **want):
    return wait_for(lambda: hub.reports and all(hub.reports[-1][1].get(dev, {}).get(k) == v for k, v in want.items()), wait)


def reports_after(event, wait):
    n, at = len(hub.reports), time.time()
    event()
    time.sleep(wait)
    return [(round(t - at, 1), s['1']['power'], s['1']['input']) for t, s in hub.reports[n:]]


try:
    for _ in range(2):
        p.clear_status()
        p.send('pair', 'start_pair', host=HOST, port=8002, timeout_s=20)
        st = p.status()
    check('paired', st['ok'])
    check('on', now(power='on', input='HDMI 1', volume=0.09))
    time.sleep(1.5)
    t, keys = time.time(), len(tv.keys)

    # ---- the list of devices
    n = hub.asked
    hub_event(p, 'config_changed', type='config_changed', files=['settings'])
    time.sleep(0.5)
    check('another file changed: the devices are not read', hub.asked == n)
    hub.devices.append(device('2'))
    hub_event(p, 'config_changed', type='config_changed', files=['settings', 'devices'])
    check('the devices changed: read at once', now(2.5, '2', power='on') and hub.asked == n + 1)
    time.sleep(1.2)

    # ---- power
    got = reports_after(lambda: ir(command='PowerOff', power='off'), 4)
    check('PowerOff that the TV missed: "on" once more, after 2 to 3 s %s' % got, len(got) == 1 and 2 <= got[0][0] <= 3.2 and got[0][1] == 'on')
    ir(command='PowerOff', power='off')
    time.sleep(1.2)
    tv.power = 'standby'
    check('PowerOff that worked: at once', now(1.5, power='off'))
    time.sleep(1)
    gets = tv.gets
    time.sleep(2)
    check('then slowly again', tv.gets == gets)
    ir('3', command='PowerOn', power='on')
    ir('3', command='PowerOn', power='on', linkedTo=['11'])
    hub_event(p, 'activity_state', type='activity_state', activity='1', power='on')
    time.sleep(1)
    check('a device that is not linked, another event: nothing', tv.gets == gets)
    ir('3', command='PowerOn', power='on', linkedTo=['1'])
    tv.power = 'on'
    check('a linked soundbar switched the TV on', now(2.5, power='on', input='HDMI 1'))
    time.sleep(5)

    # ---- input and volume
    got = reports_after(lambda: ir(command='InputHdmi2', input='HDMI 2'), 5)
    check('an input command that the TV missed: the old one, after 2 to 3 s %s' % got, len(got) == 1 and 2 <= got[0][0] <= 3.2 and got[0][2] == 'HDMI 1')
    ir(command='InputHdmi2', input='HDMI 2')
    tv.input = 'HDMI2'
    check('one that worked', now(2.2, input='HDMI 2'))
    time.sleep(4.5)
    ir(command='VolumeUp', action='press')
    ir(command='VolumeUp', action='release')
    tv.volume = 14
    check('volume by infrared', now(2.5, volume=0.14))
    time.sleep(4.5)

    # ---- the volume of a linked soundbar
    def state(i='9', to=('1',), **s):
        hub_event(p, 'device_state', type='device_state', seq=1, ts=1, devices=[dict(state_of(i, **s), linkedTo=list(to)) if to else state_of(i, **s)])
    check('nothing is linked: no list of states was read', hub.states_asked == 0)
    tv.speaker, tv.volume = 'External', 12
    hub.devices[0]['linkedDevices'] = ['9']
    hub.states = [state_of('9', 0.31, False)]
    hub_event(p, 'config_changed', type='config_changed', files=['devices'])
    ir(command='VolumeUp')
    check('linked: its state is read once, without an event', now(3, volume=0.31, muted=False) and now(1, '2', volume=0.12) and hub.states_asked == 1)
    time.sleep(4.5)
    asked, reads = hub.states_asked, len(tv.ipc.methods(0)) + len(tv.upnp.actions(0))
    state(volume=0.35, muted=False)
    check('device_state: its volume is reported', now(2.5, volume=0.35, muted=False))
    state(volume=0.35, muted=True)
    check('and its mute', now(2.5, volume=0.35, muted=True))
    n = len(hub.reports)
    state('8', volume=0.5, muted=False)
    state('9', to=(), volume=0.6, muted=False)
    state('9', to=('11', '2'), volume=0.35, muted=True)
    time.sleep(1.5)
    check('another device, no link, no change: nothing', len(hub.reports) == n)
    check('nothing was asked for it, of the TV or the Hub', hub.states_asked == asked and len(tv.ipc.methods(0)) + len(tv.upnp.actions(0)) == reads)
    hub_event(p, 'device_state', type='device_state', seq=1, ts=1, devices=[{'device': '9', 'removed': True, 'linkedTo': ['1']}])
    check('it has no state any more: the TV\'s own', now(2.5, volume=0.12, muted=False))
    # an event that comes while the list is on its way is newer than the list
    time.sleep(4.5)
    hub.states_wait = 1.5
    hub.devices[0]['name'] = 'TV'
    hub.devices[0]['linkedDevices'] = ['9', '10']
    n = hub.states_asked
    hub_event(p, 'config_changed', type='config_changed', files=['devices'])
    check('the links changed: the list is read at once', wait_for(lambda: hub.states_asked > n, 3))
    time.sleep(0.3)
    state(volume=0.44, muted=False)
    check('an event during the read of the list', now(2.5, volume=0.44))
    time.sleep(2.5)
    check('the older list does not undo it', now(0.1, volume=0.44))
    hub.states_wait = 0
    # the link is removed, and set again much later
    del hub.devices[0]['linkedDevices']
    hub_event(p, 'config_changed', type='config_changed', files=['devices'])
    check('the link is gone: the TV\'s own', now(2.5, volume=0.12))
    hub.states = [state_of('9', 0.33, False)]
    time.sleep(1.5)  # a change is reported at once then
    t3 = time.time()
    hub.devices[0]['linkedDevices'] = ['9']
    hub_event(p, 'config_changed', type='config_changed', files=['devices'])
    check('linked again: the new volume, never the one of before', now(2.5, volume=0.33) and not [s for at, s in hub.reports if at > t3 and s['1']['volume'] == 0.44])
    # a receiver that is off is not the speaker, also when it still names a volume; two that are on: the TV's own
    several = lambda: open(p.log_path).read().count('linked devices report a volume')
    hub.states.append(state_of('10', 0.7, False, 'off'))
    hub.devices[0]['linkedDevices'] = ['9', '10']
    n = hub.states_asked
    hub_event(p, 'config_changed', type='config_changed', files=['devices'])
    wait_for(lambda: hub.states_asked > n, 3)
    time.sleep(1.5)
    check('a second one that is off does not count', now(0.1, volume=0.33) and several() == 0)
    state('10', volume=0.7, muted=False)
    check('two that are on: the TV\'s own', now(2.5, volume=0.12))
    state('10', volume=0.71, muted=False)
    time.sleep(1.5)
    check('and the log says so once', several() == 1 and now(0.1, volume=0.12))
    state('10', volume=0.7, muted=False, power='off')
    check('one of them goes off: the other one', now(2.5, volume=0.33))
    state('9', volume=0.33, muted=False, power='off')
    check('only devices that are off: the TV\'s own', now(2.5, volume=0.12))
    state('9', volume=0.33, muted=False)
    check('on again: its volume', now(2.5, volume=0.33))
    # the soundbar goes off, and the TV back to its own speakers
    t2 = time.time()
    tv.speaker = 'Internal'
    state(power='off')
    check('the linked device goes off: the TV is read soon', wait_for(lambda: 'getTVStates' in tv.ipc.methods(t2), 2) and now(2.5, volume=0.12))
    state(power='off', volume=0.2)
    time.sleep(1.5)
    check('the speakers of the TV: a linked device does not count', now(0.1, volume=0.12))
    ir(command='Up')
    check('nothing was sent to the TV', len(tv.keys) == keys and tv.ipc.sets(t) == [])
    check('commands still work', send('Home') is True)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)
if failures:
    print(hub.reports[-1][1] if hub.reports else None)
print('samsung-tv events: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
