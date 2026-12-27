#!/usr/bin/env python3
"""samsung-tv: events of the Hub, against fake_tv.py. Built with the real times but slow polls, see
scripts/run_host_tests.sh. Usage: test_events.py <binary> <work dir>"""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_tv import FakeHub, FakeTv, HOST, hub_event, Remote, wait_for  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
device = lambda i: {'id': i, 'plugin': 'samsung-tv', 'stateSource': 'plugin', 'config': {'host': HOST, 'port': 8002}, 'commands': []}
hub = FakeHub(WORK, [device('1')])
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
