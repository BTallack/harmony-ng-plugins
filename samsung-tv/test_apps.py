#!/usr/bin/env python3
"""samsung-tv: apps by name, The Frame, and --probe, against fake_tv.py. Built with short times, see
scripts/run_host_tests.sh. Usage: test_apps.py <binary> <work dir>"""
import os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_tv import FakeHub, FakeTv, HOST, NO_METHOD, Remote, wait_for  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
hub = FakeHub(WORK, [{'id': '1', 'plugin': 'samsung-tv', 'stateSource': 'plugin', 'config': {'host': HOST, 'port': 8002}, 'commands': []}])
tv = FakeTv(WORK, upnp=True)
p = Plugin(BIN, WORK, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path})
send = Remote(p, hub)
says = lambda r, *words: isinstance(r, str) and all(w in r for w in words)


def now(wait=5, **want):
    return wait_for(lambda: hub.reports and all(hub.reports[-1][1].get('1', {}).get(k) == v for k, v in want.items()), wait)


def probe():
    return subprocess.run([BIN, '--probe', HOST], env=dict(os.environ, HARMONY_PLUGIN_DATA=p.data), capture_output=True, text=True, timeout=45)


def app(command):
    """The reply, and the requests on port 8001"""
    n = len(tv.app_calls)
    return send(command), tv.app_calls[n:]


try:
    # ---- before any pairing: port 8001 needs none
    r, calls = app('app:youtube')
    check('app:youtube over port 8001, without a pairing', r is True and calls == [('POST', '111299001912')] and tv.app == 'YouTube')
    check('no question on the TV for it', not tv.keys and not tv.lists and not tv.remote.conns)
    files = {f: open(os.path.join(p.data, f)).read() for f in os.listdir(p.data)}
    out = probe()
    check('--probe writes no file', files == {f: open(os.path.join(p.data, f)).read() for f in os.listdir(p.data)})
    check('--probe without a pairing', out.returncode == 0 and all(w in out.stdout for w in ('QE65Q90RATXZT', 'Port 8002: open', 'UPnP volume: 9197', '1515, not paired')))
    check('it asks nothing on the TV', 'createAccessToken' not in tv.ipc.methods() and not tv.remote.conns)
    for _ in range(2):
        p.clear_status()
        p.send('pair', 'start_pair', host=HOST, port=8002, timeout_s=20)
        st = p.status()
    check('paired', st['ok'])

    # ---- names
    r, calls = app('app:netflix')
    check('two IDs for one app: the one the TV lists', r is True and calls == [('POST', '11101200001')] and tv.lists == 1)
    r, calls = app('app:Arte')
    check('an app that only the TV knows', r is True and calls == [('POST', '9Xy.Arte')] and tv.lists == 1)
    check('app:prime video, app:PrimeVideo', app('app:prime video')[0] is True and app('app:PrimeVideo') == (True, [('POST', '3201910019365')]))
    r, calls = app('stop:prime')
    check('stop:', r is True and calls == [('DELETE', '3201910019365')] and tv.app == 'unknown')
    check('app:<ID>, launch:<ID>', app('app:111299001912') == (True, [('POST', '111299001912')]) and app('launch:9Xy.Arte')[0] is True)
    r, calls = app('app:spotify')
    check('not installed: said', says(r, 'not installed') and calls == [('POST', '3201606009684')] and not tv.launched)
    check('a name nobody knows', says(send('app:nonsense'), 'does not list this app'))
    check('stop: an app that is not there', says(send('stop:spotify'), 'not installed'))
    n = len(tv.app_calls)
    check('no way out of the path', all(says(send(c), 'does not list') for c in ('app:1.2/../3', 'app:a b/c.d', 'app:x\r\nX: 1\r\n.y')) and len(tv.app_calls) == n)
    check('no name', says(send('app:'), 'wrong value'))
    tv.apps['3301'], tv.apps['3302'] = 'Tele 2.0 Play', 'Sport.tv'
    time.sleep(1.6)
    check('names with a dot', app('app:tele 2.0 play') == (True, [('POST', '3301')]) and app('app:Sport.tv') == (True, [('POST', '3302')]))
    tv.apps['3201606009684'] = 'Spotify'
    time.sleep(1.6)
    n = tv.lists
    check('installed meanwhile: the list is read again', send('app:spotify') is True and tv.app == 'Spotify' and tv.lists == n + 1)

    # ---- a TV that does not start apps over port 8001
    tv.app_http = False
    check('then over the remote connection', send('app:netflix') is True and wait_for(lambda: tv.launched == ['11101200001'], 1))
    p.stop()
    tv.app_list = False
    p = send.p = Plugin(BIN, WORK, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path})
    r = send('app:netflix')
    check('no list either: the newest ID (%.1f s)' % send.took, r is True and wait_for(lambda: tv.launched[1:] == ['3201907018807'], 1) and send.took < 4)
    r = send('app:youtube')
    check('it is not waited for again', r is True and send.took < 0.5)
    tv.app_http = tv.app_list = True

    # ---- not a Frame
    check('ArtModeOn: only on The Frame', says(send('ArtModeOn'), 'Only The Frame'))
    check('its Art Mode is not asked for', 'artModeControl' not in tv.ipc.methods())

    # ---- The Frame
    tv.frame, tv.app = True, 'unknown'
    check('on', now(power='on', input='HDMI 1'))
    check('ArtModeOn', send('ArtModeOn') is True and tv.screen == 'art')
    check('Art Mode is reported as off', now(power='off', input=None))
    t = time.time()
    check('no function counts as missing because of it', time.sleep(2.5) is None and ' n\n' not in open(os.path.join(p.data, 'caps-' + HOST)).read())
    check('PowerOn ends it', send('PowerOn') is True and tv.screen == 'normal' and now(power='on', input='HDMI 1'))
    t = time.time()
    check('PowerOn again: nothing is set', send('PowerOn') is True and tv.ipc.sets(t) == [])
    tv.screen, tv.art_standby = 'art', True
    check('a Frame that says "standby" with its art', now(power='off'))
    check('PowerOn: on, and the art ends', send('PowerOn') is True and wait_for(lambda: tv.screen == 'normal', 2) and now(power='on'))
    tv.screen = 'art'
    time.sleep(0.6)
    check('PowerOff there: off completely', send('PowerOff') is True and tv.power == 'standby')
    tv.power, tv.art_standby, tv.screen = 'on', False, 'art'
    hub.devices[0]['config']['art_mode_off'] = send.cfg['art_mode_off'] = False
    check('without the setting: on', now(power='on', input=None))
    check('and PowerOn leaves the art', send('PowerOn') is True and tv.screen == 'art')
    check('ArtModeOff', send('ArtModeOff') is True and tv.screen == 'normal')

    out = probe()
    print(out.stdout)
    check('--probe of a paired TV', out.returncode == 0 and all(w in out.stdout for w in ('IP Control: 1515\n', 'pictureModeControl: yes', 'FrameTVSupport: true')))
    check('nothing private in it', not any(w in out.stdout + out.stderr for w in (HOST, 'TOKEN', 'REMOTE', 'ID-1', 'HW-Q90R')))
    check('no question, and one pairing of each kind', tv.ipc.methods().count('createAccessToken') == 1)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)
if failures:
    print(hub.reports[-1][1] if hub.reports else None, tv.app_calls, tv.launched)
print('samsung-tv apps: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
