#!/usr/bin/env python3
"""samsung-tv: the commands over IP Control, what a TV can do, power, and the replies to the Hub, against
fake_tv.py. Built with -DIPC_REST_MS=2000. Usage: test_commands.py <samsung_tv binary> <work dir>"""
import http.server, os, ssl, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_tv import FAILED, FakeHub, FakeTv, HOST, NO_METHOD, NOT_SUPPORTED, REFUSED, Remote, wait_for  # noqa: E402
from fake_ws import Plugin, check, failures, make_cert  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
REST = 2.2
hub = FakeHub(WORK)
tv = FakeTv(WORK)
env = {'HARMONY_HUB_SOCKET': hub.path}
p = Plugin(BIN, WORK, 'samsung-tv', env)
send = Remote(p, hub)
caps_path = os.path.join(p.data, 'caps-' + HOST)


def caps():
    try:
        return dict(l.split(' ', 1) for l in open(caps_path).read().splitlines())
    except OSError:
        return {}


def pair():
    p.clear_status()
    p.send('pair', 'start_pair', host=HOST, port=8002, timeout_s=20)
    return p.status()


def saw(keys, since=0):
    """The remote connection got exactly these keys. The reply to a key says sent, so it may be faster"""
    return wait_for(lambda: tv.pressed(since) == keys, 1)


def says(r, *words):
    return isinstance(r, str) and all(w in r for w in words)


try:
    # ---- without IP Control: as 1.3.0, and replies
    check('not paired: HDMI 2 is the remote key, and the reply says sent', send('HDMI 2') is True and saw([('Click', 'KEY_HDMI2')], 0))
    check('a picture mode needs IP Control', says(send('PictureMovie'), 'needs IP Control', 'Pair with TV'))
    check('a key: reply', send('Home') is True and saw([('Click', 'KEY_HDMI2'), ('Click', 'KEY_HOME')]))
    t = time.time()
    r = [send('VolumeUp', 'press'), send('VolumeUp', 'repeat', 0.3), send('VolumeUp', 'release', 0.3)]
    check('press: one reply; repeat and release: none', r == [True, None, None] and saw([('Press', 'KEY_VOLUP'), ('Release', 'KEY_VOLUP')], t))
    check('an unknown command: refused', says(send('NoSuchThing'), 'does not know'))
    check('IP Control was never asked', tv.ipc.calls == [])

    pair()          # the remote control asked its question
    st = pair()     # and now IP Control
    check('paired: the message says what the TV has', st and st['ok'] and 'inputs, picture, sound, speaker' in st['message'])
    check('it was only read, nothing set', tv.ipc.sets() == [])
    check('and stored', caps().get('port') == '1515' and caps().get('model') == 'QE65Q90RATXZT' and caps().get('inputSourceControl') == 'r')

    # ---- commands over IP Control
    t = time.time()
    check('HDMI 3 goes over IP Control', send('HDMI 3') is True and tv.input == 'HDMI3' and tv.pressed(t) == [])
    check('fast (%.0f ms)' % (send.took * 1000), send.took < 0.5)
    check('the first success is stored', wait_for(lambda: caps().get('inputSourceControl') == 'rs'))
    before = os.stat(caps_path).st_mtime_ns
    send('HDMI 1'), send('HDMI 2')
    check('and the file not written again', os.stat(caps_path).st_mtime_ns == before)
    t = time.time()
    check('held: selected once', send('HDMI 4', 'press') is True and send('HDMI 4', 'repeat', 0.2) is None and send('HDMI 4', 'release', 0.2) is None
          and tv.ipc.sets(t) == [('inputSourceControl', {'inputSource': 'HDMI4'})])
    check('TV', send('TV') is True and tv.input == 'TV')
    check('PictureMovie, SoundAmplify', send('PictureMovie') is True and send('SoundAmplify') is True and (tv.picture, tv.sound) == ('Movie', 'Amplify'))
    check('picture:<value> as the TV writes it', send('picture:Entertainment') is True and tv.picture == 'Entertainment')
    check('input:<value>', send('input:HDMI2') is True and tv.input == 'HDMI2')
    check('Backlight 40', send('Backlight', value=40) is True and tv.levels['backlight'] == 40)
    check('Brightness -3', send('Brightness', value=-3) is True and tv.levels['brightness'] == -3)
    check('Brightness 9: refused here, not sent', says(send('Brightness', value=9), 'wrong value') and tv.levels['brightness'] == -3)
    check('InputUSB: the TV refuses it, with its name', says(send('InputUSB'), 'refused USB'))
    check('a refused value is no missing function', caps().get('inputSourceControl') == 'rs' and send('HDMI 1') is True)
    check('PictureFilmmaker on this TV: refused', says(send('PictureFilmmaker'), 'refused FilmmakerMode'))

    # ---- speakers
    check('SpeakerExternal with one device: that one', send('SpeakerExternal') is True and tv.speaker == 'External')
    check('SpeakerTV', send('SpeakerTV') is True and tv.speaker == 'Internal')
    tv.speakers.append({'deviceName': 'Kitchen "2"', 'deviceId': 'ID-2'})
    t = time.time()
    check('speaker:<name>', send('speaker:kitchen "2"') is True and ('externalSpeakerControl', {'deviceName': 'Kitchen "2"', 'deviceId': 'ID-2'}) in tv.ipc.sets(t))
    t = time.time()
    check('SpeakerExternal with two: the one used last', send('SpeakerExternal') is True and tv.ipc.sets(t)[-1][1].get('deviceId') == 'ID-2')
    check('speaker:<unknown>: refused, with the names', says(send('speaker:Attic'), 'HW-Q90R', 'Kitchen'))
    tv.speakers[:] = [{'deviceName': 'A', 'deviceId': '1'}, {'deviceName': 'B', 'deviceId': '2'}]
    check('several, none used before: refused, with the names', says(send('SpeakerExternal'), 'A, B'))
    tv.speakers[:] = []
    check('none: said', says(send('SpeakerExternal'), 'no external speaker'))

    # ---- any method
    t = time.time()
    check('ip:<method> name=value', send('ip:contrastControl contrast=30') is True and tv.levels['contrast'] == 30)
    tv.no['energySavingSolutionControl'] = FAILED
    send('ip:energySavingSolutionControl energySavingSolution=Very Low mode=true level=007')
    check('values: text with spaces, true, a number with zeros stays text',
          tv.ipc.sets(t)[-1] == ('energySavingSolutionControl', {'energySavingSolution': 'Very Low', 'mode': True, 'level': '007'}))
    n = len(tv.ipc.calls)
    check('ip:createAccessToken: refused, however written', says(send('ip:createAccessToken'), 'Pair with TV')
          and says(send('ip:CREATEACCESSTOKEN'), 'Pair with TV') and len(tv.ipc.calls) == n)
    check('ip: with nonsense: refused', says(send('ip:'), 'wrong value') and says(send('ip:foo bar'), 'wrong value')
          and says(send('ip:fo"o a=b'), 'wrong value') and len(tv.ipc.calls) == n)

    # ---- a function the TV does not have
    tv.no['inputSourceControl'] = NO_METHOD
    t = time.time()
    check('-32601: the remote key at once', send('HDMI 2') is True and saw([('Click', 'KEY_HDMI2')], t))
    check('stored, after a look at the picture', wait_for(lambda: caps().get('inputSourceControl') == 'n') and tv.ipc.methods(t)[-1] == 'pictureModeControl')
    t = time.time()
    check('the next one goes to the key without asking', send('HDMI 3') is True and saw([('Click', 'KEY_HDMI3')], t) and tv.ipc.methods(t) == [])
    check('without a key: said', says(send('InputAV'), 'does not have this function'))
    del tv.no['inputSourceControl']

    # Ambient Mode and Art Mode hide functions for the moment
    tv.screen = 'ambient'
    check('sound mode in Ambient Mode: refused', says(send('SoundStandard'), 'Ambient Mode'))
    time.sleep(0.4)
    check('but not stored', caps().get('soundModeControl') == 'rs')
    tv.screen = 'normal'
    check('and works again after it', send('SoundStandard') is True and tv.sound == 'Standard')
    tv.no['soundModeControl'] = NOT_SUPPORTED
    send('SoundAmplify')
    check('-32001 counts like -32601', wait_for(lambda: caps().get('soundModeControl') == 'n'))
    tv.no.clear()
    check('Pair reads it all again', pair()['ok'] and caps().get('soundModeControl') == 'r' and caps().get('inputSourceControl') == 'r')

    # ---- power
    t = time.time()
    check('PowerOn while on: nothing, ok', send('PowerOn') is True and tv.ipc.sets(t) == [] and tv.pressed(t) == [])
    check('PowerOff over IP Control', send('PowerOff') is True and tv.power == 'standby' and tv.pressed(t) == [])
    t = time.time()
    check('PowerOff in standby: nothing, ok', send('PowerOff') is True and tv.ipc.sets(t) == [] and tv.power == 'standby')
    check('PowerOn in standby', send('PowerOn') is True and tv.power == 'on' and tv.pressed(t) == [])
    tv.no['powerControl'] = NO_METHOD
    t = time.time()
    check('no powerControl: the power key', send('PowerOff') is True and saw([('Click', 'KEY_POWER')], t) and tv.power == 'standby')
    check('and on again', send('PowerOn') is True and wait_for(lambda: tv.power == 'on'))
    del tv.no['powerControl']
    pair()
    tv.power_off_reply = False
    t = time.time()
    r = send('PowerOff')
    time.sleep(0.5)
    check('powerOff works but its answer is lost: the power key does not switch the TV on again', r is True and tv.power == 'standby' and tv.pressed(t) == [])
    tv.power_off_reply = True
    time.sleep(REST)     # IP Control rests after the failure
    send('PowerOn')

    # ---- failures
    t = time.time()
    tv.ipc.hang = True
    r = send('HDMI 1')
    check('IP Control hangs: the remote key after 2 s', r is True and 1.8 < send.took < 2.6 and saw([('Click', 'KEY_HDMI1')], t))
    check('the next one at once', send('HDMI 2') is True and send.took < 0.3)
    check('without a key: said', says(send('PictureMovie'), 'does not answer') and send.took < 0.3)
    tv.ipc.hang = False
    time.sleep(REST)
    check('after the rest IP Control again', send('HDMI 4') is True and tv.input == 'HDMI4')
    tv.ipc.hang = True
    t = time.time()
    p.send('PictureMovie', config=send.cfg)
    time.sleep(0.2)
    lat = []
    for _ in range(8):
        s = time.time()
        check('a key while IP Control hangs', send('Up') is True) if not _ else send('Up')
        lat.append(send.took)
    check('is not delayed (slowest %.0f ms)' % (max(lat) * 1000), max(lat) < 0.1)
    tv.ipc.hang = False
    time.sleep(REST + 2)

    # rejected token
    tv.ipc.tokens.clear()
    t = time.time()
    check('token rejected: the remote key', send('HDMI 1') is True and saw([('Click', 'KEY_HDMI1')], t))
    check('without a key: said', says(send('PictureMovie'), 'rejected', 'Pair with TV'))
    time.sleep(1)
    check('and never a new token by itself', 'createAccessToken' not in tv.ipc.methods(t) and tv.ipc.methods(t) == ['inputSourceControl'])
    check('until the user pairs', pair()['ok'] and send('PictureMovie') is True and tv.picture == 'Movie')
    check('one request at a time, always', tv.ipc.most == 1)

    # ---- settings
    send.cfg['ip_control'] = False
    t = time.time()
    check('IP Control off on the device: the remote key', send('HDMI 2') is True and saw([('Click', 'KEY_HDMI2')], t) and tv.ipc.methods(t) == [])
    del send.cfg['ip_control']

    # ---- the user's own method: what the TV says to it is not learned
    was = caps()
    check('ip: without a value, which this TV calls no method: refused', says(send('ip:volumeUpDnControl'), 'does not have'))
    time.sleep(0.5)
    check('it does not count for the plugin', caps() == was and 'volumeUpDnControl' not in was)

    # ---- another model at the address
    tv.no['speakerSelectControl'] = NO_METHOD
    tv.model = 'QE55S95D'
    send('PowerOn')
    check('another model: read again', wait_for(lambda: caps().get('model') == 'QE55S95D' and caps().get('speakerSelectControl') == 'n', 5))
    tv.no.clear()

    # ---- the plugin starts again: what is stored counts
    n = p.stop()
    p = Plugin(BIN, WORK, 'samsung-tv', env)
    send.p = p
    t = time.time()
    check('after a restart: HDMI 3 over IP Control at once', send('HDMI 3') is True and tv.input == 'HDMI3' and tv.ipc.methods(t) == ['inputSourceControl'])

    # ---- the remote connection is missing: keys over IP Control
    tv.remote_off()
    t = time.time()
    check('no remote connection: Home over IP Control', send('Home') is True and tv.ipc.sets(t) == [('remoteKeyControl', {'remoteKey': 'firstScreen'})])
    v = tv.volume
    check('VolumeUp too', send('VolumeUp') is True and tv.volume == v + 1)
    check('a key it does not have: said', says(send('Tools'), 'does not answer'))
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(*make_cert(WORK, 'tv'))
    srv = http.server.HTTPServer((HOST, 8002), http.server.BaseHTTPRequestHandler)   # answers 501
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    check('the TV refuses the WebSocket: Home over IP Control', send('Home') is True and p.logged('upgrade on'))
    log = open(p.log_path).read()
    check('no token in the log', 'IPC-TOKEN' not in log and 'REMOTE' not in log)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)
print('samsung-tv commands: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
