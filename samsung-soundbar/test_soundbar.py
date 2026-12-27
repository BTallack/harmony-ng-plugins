#!/usr/bin/env python3
"""samsung-soundbar against a fake soundbar with WAM (scripts/fake_wam.py). Built with short times, see
scripts/run_host_tests.sh. Usage: test_soundbar.py <binary> <work dir> [part]
part: commands, sound, state or finding; all without it"""
import http.server, json, os, subprocess, sys, threading, time
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.join(HERE, '..', 'scripts'), os.path.join(HERE, '..', 'samsung-tv')]
from fake_tv import FakeHub, hub_event, Remote, wait_for  # noqa: E402
from fake_upnp import FakeUpnp  # noqa: E402
from fake_wam import FakeWam  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = os.path.abspath(sys.argv[1]), '.'  # relative: a socket's path has 107 characters at most
os.makedirs(sys.argv[2], exist_ok=True)
os.chdir(sys.argv[2])
PART = sys.argv[3] if len(sys.argv) > 3 else os.environ.get('PART', '')
HOST = '127.0.0.1'
DOWN = os.path.join(WORK, 'no-network')     # samsung-tv/test_net.h
os.environ['TEST_NET_DOWN'] = DOWN
hub = FakeHub(WORK)
key = lambda name, cmd: {'name': name, 'keyCode': 'PLUGIN:samsung-soundbar:' + cmd}


def device(i, host=HOST, inputs=None, commands=(), source='plugin', **config):
    d = {'id': i, 'plugin': 'samsung-soundbar', 'stateSource': source, 'config': dict({'host': host}, **config), 'commands': list(commands)}
    if inputs is not None:
        d['inputs'] = inputs
    return d


def start(name, devices=()):
    global p, send
    hub.devices[:] = devices
    hub.reports.clear()
    p = Plugin(BIN, os.path.join(WORK, name), 'samsung-soundbar', {'HARMONY_HUB_SOCKET': hub.path})
    send = Remote(p, hub)
    send.cfg = {'host': HOST}


def cpu():
    """Processor time of the plugin so far, in seconds"""
    f = open('/proc/%d/stat' % p.proc.pid).read().rsplit(')', 1)[1].split()
    return (int(f[11]) + int(f[12])) / os.sysconf('SC_CLK_TCK')


def busy(seconds):
    """The part of the next seconds that it needs the processor"""
    c = cpu()
    time.sleep(seconds)
    return (cpu() - c) / seconds


def stop():
    ident = open(os.path.join(p.data, 'client-id')).read() if os.path.exists(os.path.join(p.data, 'client-id')) else 'none'
    check('stops on SIGTERM', p.stop() == 0)
    log = open(p.log_path).read()
    check('no address in the log', '127.0.0.' not in log and '.test' not in log)
    check('no MAC address, token or ID in the log', 'AA:BB' not in log and 'TOKEN' not in log and ident not in log)


def caps(host=HOST):
    try:
        return open(os.path.join(p.data, 'caps-' + host)).read()
    except OSError:
        return ''


def missing():
    """The inputs that the plugin stored as missing"""
    return [l[3:].split('|') for l in caps().split('\n') if l.startswith('no ')][0]


def says(r, *words):
    return isinstance(r, str) and all(w in r for w in words)


def now(dev='1', wait=5, **want):
    return wait_for(lambda: hub.reports and all(hub.reports[-1][1].get(dev, {}).get(k) == v for k, v in want.items()), wait)


def pair(timeout=25, **config):
    p.clear_status()
    p.send('pair', 'start_pair', timeout_s=30, **config)
    return p.status(timeout)


def commands():
    bar = FakeWam()
    start('c')
    t = time.time()
    check('first command: found at once', send('Volume', value=12) is True and bar.volume == 12 and send.took < 0.5)
    check('stored', wait_for(lambda: 'wam 56001' in caps() and 'model HW-Q90R' in caps() and 'wam.volume rs' in caps(), 8))
    check('a check reads only', [m for m, _ in bar.sets(t)] == ['SetVolume'] and 'GetPlayStatus' not in bar.methods(t))
    # volume
    check('VolumeUp, VolumeDown', send('VolumeUp') is True and bar.volume == 13 and send('VolumeDown') is True and bar.volume == 12)
    bar.volume = 30     # nobody told the plugin
    check('from the value it has now', send('VolumeUp') is True and bar.volume == 31)
    send.cfg = {'host': HOST, 'max_volume': 33, 'volume_step': 3}
    check('step 3, never past the limit', send('VolumeUp') is True and send('VolumeUp') is True and bar.volume == 33)
    check('Volume 90 stops there', send('Volume', value=90) is True and bar.volume == 33)
    bar.volume = 50
    check('louder already: up does not make it quieter', send('VolumeUp') is True and bar.volume == 50 and send('VolumeDown') is True and bar.volume in (33, 47))
    check('Volume 101: refused', says(send('Volume', value=101), 'wrong value'))
    send.cfg = {'host': HOST}
    bar.volume, bar.delay = 10, 0.25
    n = len(bar.calls)
    send('VolumeUp', 'press')
    for _ in range(9):
        p.send('VolumeUp', 'repeat', config=send.cfg)
        time.sleep(0.1)
    p.send('VolumeUp', 'release', config=send.cfg)
    check('held, on a slow soundbar: the steps add up (press 1, repeats 2)', wait_for(lambda: bar.volume == 29, 3))
    check('with few requests (%d)' % (len(bar.calls) - n), len(bar.calls) - n <= 8)
    bar.delay = 0
    # mute
    check('MuteOn, MuteOff, MuteToggle twice', send('MuteOn') is True and bar.mute and send('MuteOff') is True and not bar.mute
          and send('MuteToggle') is True and bar.mute and send('MuteToggle') is True and not bar.mute)
    bar.other = bar.message('VolumeLevel', '<volume>77</volume>')
    check('the answer of another client is not ours', send('Volume', value=20) is True and bar.volume == 20 and send.took < 1)
    # inputs
    check('InputHDMI1', send('InputHDMI1') is True and bar.function == 'hdmi1')
    t = time.time()
    check('InputTV: optical at once', send('InputTV') is True and bar.function == 'optical' and bar.sets(t) == [('SetFunc', {'function': 'optical'})])
    t = time.time()
    r = send('InputAux')
    check('an input it does not have: said (%.1f s)' % send.took, says(r, 'does not have this input') and send.took < 4)
    t = time.time()
    check('its own list says no: stored, refused at once', says(send('InputAux'), 'does not have this input') and send.took < 0.2 and bar.methods(t) == [] and 'aux' in missing())
    check('input:earc while it is on already: no answer, but it is there', send('input:optical') is True)
    check('InputWiFi', send('InputWiFi') is True and bar.function == 'wifi' and send.took < 0.5 and send('InputTV') is True)
    bar.wifi_is = 'wifiidle'
    check('Wi-Fi by another name', send('InputWiFi') is True and send.took < 0.5 and send('input:wifiidle') is True and send('InputTV') is True)
    check('InputTVSpeakers: answered when it went out', send('InputTVSpeakers') is True and send.took < 0.3)
    check('and the next command does not wait', send('Volume', value=21) is True and send.took < 0.3)
    check('it changes later', wait_for(lambda: bar.mode == 'hdmitvspeaker', 3))
    # sound
    check('EQPop, by the number in its list', send('EQPop') is True and bar.preset == 1)
    check('eq:jazz', send('eq:jazz') is True and bar.preset == 2)
    check('EQClassic: not in the list', says(send('EQClassic'), 'no such preset', 'NONE'))
    bar.limits = {'eqbass': (0, 5)}
    check('BassUp: two answers, the second counts', send('BassUp') is True and bar.eqbass == 5)
    check('at its limit: ok, nothing changed', send('BassUp') is True and bar.eqbass == 5)
    check('TrebleDown, WooferUp, RearUp', send('TrebleDown') is True and send('WooferUp') is True and send('RearUp') is True
          and (bar.eqtreble, bar.woofer, bar.rear) == (4, 6, 1))
    bar.rear_connected = False
    check('RearUp without rear speakers', says(send('RearUp'), 'not connected'))
    check('SleepTimer in minutes', send('SleepTimer', value=30) is True and bar.sleep == ('start', 1800) and send('SleepTimer', value=0) is True and bar.sleep == ('off', 0))
    check('VoiceFeedbackOff', send('VoiceFeedbackOff') is True and not bar.audioui)
    # own methods
    t = time.time()
    check('uic:SetAutoUpdate', send('uic:SetAutoUpdate str:autoupdate=off') is True and bar.sets(t) == [('SetAutoUpdate', {'autoupdate': 'off'})])
    t = time.time()
    check('values with spaces and signs', send('uic:SetSpkName cdata:spkname=My <Room> str:x=a "b" & c dec:n=5') is True
          and bar.sets(t) == [('SetSpkName', {'x': 'a &quot;b&quot; &amp; c', 'n': '5', 'spkname': 'My <Room>'})])
    n = len(bar.calls)
    never = ['FactoryReset', 'SetAp', 'setapmanual', 'SetIpInfo', 'SetBuyer', 'SetSwuServerType', 'SetSwuTestServer', 'SetManualSpeakerUpgrade',
             'SetDebugMode', 'SetUartOnOff', 'SetBtDut', 'SetShopMode', 'SetUrlPlayback', 'GetApPasswordInfo', 'getaplist']
    check('dangerous methods: never sent', all(says(send(pre + m), 'never sends') for m in never for pre in ('uic:', 'cpm:')))
    check('nor hidden in another one', all(says(send(c), 'wrong value') for c in ('uic:X</name><name>FactoryReset', 'uic:', 'uic:Set Ap', 'uic:X str:a"/><name>SetAp</name>=1')))
    check('nothing went out', len(bar.calls) == n)
    check('Play goes to CPM', send('Play') is True and bar.calls[-1][1:] == ('SetPlaybackControl', {'playbackcontrol': 'play'}, 'CPM'))
    check('an unknown command: refused', says(send('Nonsense'), 'does not know'))
    # power
    t = time.time()
    check('PowerOn while on: nothing', send('PowerOn') is True and bar.sets(t) == [])
    check('PowerOff, PowerToggle, PowerToggle', send('PowerOff') is True and bar.powerStatus == 0 and send('PowerToggle') is True and bar.powerStatus == 1
          and send('PowerToggle') is True and bar.powerStatus == 0)
    send('PowerOn')
    bar.silent.add('SetFunc')
    threading.Timer(1, bar.silent.remove, ['SetFunc']).start()
    t = time.time()
    r = send('InputHDMI2')
    check('PowerOn, then an input that it ignores for 1 s: sent again (%.1f s)' % send.took, r is True and bar.function == 'hdmi2'
          and len(bar.sets(t)) == 2 and send.took < 3)
    bar.silent |= {'SetFunc', 'GetFunc'}
    send('PowerOff'), send('PowerOn')
    threading.Timer(1, bar.silent.difference_update, [{'SetFunc', 'GetFunc'}]).start()
    check('it does not even tell its input: the same', send('InputHDMI1') is True and bar.function == 'hdmi1')
    bar.stop()
    check('off the network: a command is refused', says(send('InputHDMI1'), 'does not answer'))
    check('PowerOff then: ok, it is off', send('PowerOff') is True)
    check('PowerOn without a MAC address: said', says(send('PowerOn'), 'MAC address'))
    send.cfg['mac'] = 'AA:BB:CC:00:11:33'
    check('PowerOn with one: ok with the first packet', send('PowerOn') is True and send.took < 2)
    r = send('InputBluetooth')
    check('an input while it is being woken: ok at once', r is True and send.took < 0.3 and send('InputHDMI2') is True and send.took < 1.5)
    bar.powerStatus, t = 0, time.time()
    bar.start()
    check('it answers, but is in standby: switched on', wait_for(lambda: bar.powerStatus == 1, 7))
    check('then the last input, once (%.1f s)' % (time.time() - t), wait_for(lambda: bar.function == 'hdmi2', 2) and time.time() - t < 2.5
          and [m for m, _ in bar.sets(t)] == ['SetPowerStatus', 'SetFunc'])
    bar.stop()
    send('PowerOn'), send('InputHDMI1'), send('PowerOff')
    t = time.time()
    bar.start()
    time.sleep(2)
    check('PowerOff: the input is forgotten', bar.sets(t) == [] and bar.function == 'hdmi2')
    bar.stop()
    send('PowerOn')
    n = open(p.log_path).read().count('Wake-on-LAN sent')
    time.sleep(1.2)
    c = busy(2)
    check('waiting for it needs no processor time (%d %%)' % (100 * c), c < 0.2)
    check('PowerOff ends the waking', send('PowerOff') is True)
    time.sleep(5.5)
    check('no more packets', open(p.log_path).read().count('Wake-on-LAN sent') == n)
    stop()
    # another soundbar: it knows only "arc", and leaves entries of its list empty
    bar = FakeWam(55001, model='HW-OTHER')
    bar.arc_is, bar.function, bar.silent = 'arc', 'hdmi1', set()
    bar.inputs -= {'optical', 'hdmi1'}
    bar.feature.update(optical='', coaxial='', usb='')
    bar.feature = {'wifiidle' if k == 'wifidlna' else k: v for k, v in bar.feature.items()}      # as a HW-Q950A has it
    start('c2')
    time.sleep(1.2)     # it is on for a while
    check('port 55001, InputTV: optical does nothing, so arc (%.1f s)' % (send('InputTV') is True and send.took), bar.function == 'arc' and send.took < 4.8)
    check('kept', wait_for(lambda: 'tv arc' in caps() and 'wam 55001' in caps(), 8))
    check('its list: yes, no, and nothing for an empty entry', wait_for(lambda: 'has avsource|wifi|bt|hdmi1|hdmi2\n' in caps() and 'hasnt aux|hdmi3|hdmi4\n' in caps(), 8))
    r = [send('InputHDMI1') for _ in range(3)]
    check('an input of its list that does nothing: said, never stored', all(says(x, 'did not switch') for x in r) and 'hdmi1' not in missing())
    r = [send('InputCoaxial') for _ in range(2)]
    check('an empty entry: stored the second time', says(r[0], 'did not switch') and says(r[1], 'does not have this input') and missing() == ['coaxial'])
    check('PowerOff, PowerOn', send('PowerOff') is True and send('PowerOn') is True)
    r = [send('InputUSB') for _ in range(2)]
    check('just switched on: that try does not count', all(says(x, 'did not switch') for x in r) and 'usb' not in missing())
    check('the next one does', says(send('InputUSB'), 'does not have this input') and 'usb' in missing())
    check('SoundGame where it can be set', send('SoundGame') is True and bar.soundMode == 'game')
    bar.ng.add('SetMute')
    check('refused: said', says(send('MuteOn'), 'refused'))
    bar.ng.add('SetWooferLevel')
    check('a step too', says(send('WooferUp'), 'refused'))
    bar.other = bar.message('MuteStatus', '<errCode>1</errCode>', ok=False)
    check('a refusal for another client does not count', send('InputHDMI2') is True and bar.function == 'hdmi2' and 'hdmi2' not in missing())
    bar.stop()
    stop()


def sound():
    code = 'G:Samsung 16 and 20 Bit:()(0x0CF0_1x0DE21)():3'
    bar, sent = FakeWam(), []

    def ir(body, status=200):
        sent.append(body)
        threading.Thread(target=bar.key, daemon=True).start()
        return status

    def pressed():
        n = len(sent)
        sent.clear()
        return n
    hub.on_ir = ir
    start('m')
    send('MuteOff')
    time.sleep(1.2)     # it is on for a while
    bar.asleep = 2
    r = send('SoundSurround')
    check('sound mode that can only be read: the network first, then the key (%.1f s)' % send.took, r is True and bar.soundMode == 'surround'
          and ('SetSoundMode', {'soundmode': 'surround'}) in bar.sets() and send.took < 4.8)
    check('as infrared, by the Hub', sent[0] == {'pronto': code} and pressed() == 4)
    check('the key changed the mode: the network cannot', wait_for(lambda: 'wam.sound rx' in caps(), 8))
    check('the second value', send('SoundGame') is True and bar.soundMode == 'game')
    t = time.time()
    pressed()
    check('the network is not tried again', send('SoundAdaptive') is True and 'SetSoundMode' not in bar.methods(t) and pressed() == 1)
    t = time.time()
    check('it is in that mode already: nothing goes out', send('SoundAdaptive') is True and pressed() == 0 and bar.sets(t) == [] and send.took < 0.2)
    check('SoundStandard: the same way, the equalizer is not touched', send('SoundStandard') is True and bar.soundMode == 'standard' and pressed() == 1 and bar.sets(t) == [])
    check('sound:<value>', send('sound:GAME') is True and bar.soundMode == 'game' and pressed() == 2)
    r = send('SoundMovie')
    check('a mode it does not have: said after one round, and the mode is as before', says(r, 'does not have this sound mode') and pressed() == 4 and bar.soundMode == 'game')
    # the TV holds it
    bar.held = True
    r = send('SoundAdaptive')
    check('an app holds the mode: said (%.1f s)' % send.took, says(r, 'did not change', 'pause') and pressed() == 5 and send.took < 4.8)
    bar.held = False
    # a press that works late
    bar.slow = 0.25
    check('a slow soundbar: it ends in the right mode', send('SoundSurround') is True and (time.sleep(0.8) or bar.soundMode == 'surround'))
    bar.slow = 0
    pressed()
    # other commands
    bar.asleep, bar.soundMode = 3, 'standard'
    p.send('SoundAdaptive', config=send.cfg, id='a')
    time.sleep(0.25)
    check('a volume command does not wait for it (%.1f s)' % (send('Volume', value=33) is True and send.took), bar.volume == 33 and send.took < 0.4 and bar.soundMode != 'adaptive sound')
    check('and it goes on', wait_for(lambda: bar.soundMode == 'adaptive sound', 4))
    time.sleep(0.6)
    bar.asleep = 3
    p.send('SoundStandard', config=dict(send.cfg, sound_ir=''), id='b')
    p.send('SoundGame', config=send.cfg, id='c')
    time.sleep(0.2)
    check('another mode takes its place', send('SoundSurround') is True and bar.soundMode == 'surround')
    time.sleep(0.8)
    check('and stays', bar.soundMode == 'surround')
    # the code
    pressed()
    send.cfg = {'host': HOST, 'sound_ir': '0000 006D 0001 0000 0015 0015'}
    check('a code of the user', send('SoundGame') is True and sent[0] == {'pronto': '0000 006D 0001 0000 0015 0015'})
    pressed()
    for none in ('', 'none', 'None'):
        send.cfg = {'host': HOST, 'sound_ir': none}
        check('no code (%r): said' % none, says(send('SoundSurround'), 'only by infrared', 'settings') and pressed() == 0)
    long = '0000 006D ' + '0015 ' * 597 + '001'
    send.cfg = {'host': HOST, 'sound_ir': long}
    check('a learned code of %d characters: whole' % len(long), len(long) == 2998 and send('SoundStandard') is True and sent[0] == {'pronto': long})
    pressed()
    for more in ('5 ', '5 ' * 1500):
        send.cfg = {'host': HOST, 'sound_ir': long + more}
        check('one of %d: said, never sent' % len(long + more), says(send('SoundSurround'), 'too long', '2998') and pressed() == 0)
    send.cfg = {'host': HOST, 'sound_ir': 'G:"x'}
    check('a code that is none: said, never sent', says(send('SoundSurround'), 'does not understand') and pressed() == 0)
    send.cfg = {'host': HOST}
    hub.on_ir = lambda body: ir(body, 400)
    check('the Hub does not know the code: said', says(send('SoundSurround'), 'does not understand'))
    hub.on_ir = lambda body: 500
    check('the Hub cannot send: said', says(send('SoundGame'), 'could not send'))
    hub.on_ir = lambda body: time.sleep(5) or 200
    r, c = send('SoundGame'), cpu()
    check('the Hub does not answer: said (%.1f s, %.2f s of processor time)' % (send.took, c), says(r, 'could not send') and send.took < 4.8)
    hub.on_ir = ir
    bar.silent.add('GetSoundMode')
    check('the mode cannot be read: said', says(send('SoundGame'), 'does not tell') if send.took else False)
    bar.stop()
    check('off the network: said', says(send('SoundGame'), 'does not answer'))
    stop()
    # a soundbar that takes the mode over the network
    bar = FakeWam()
    bar.silent = set()
    pressed()
    start('m2')
    send('MuteOff')
    time.sleep(1.2)     # it is on for a while
    bar.held = True
    r = [send(c) for c in ('SoundSurround', 'SoundGame')]
    bar.held = False
    check('held by the TV, two modes: said, and nothing is stored', all(says(x, 'pause') for x in r) and pressed() == 10 and 'wam.sound rx' not in caps())
    check('where the network can set it: no infrared', send('SoundGame') is True and bar.soundMode == 'game' and send('SoundStandard') is True
          and pressed() == 0 and 'Set7bandEQMode' not in bar.methods())
    bar.stop()
    stop()


def state():
    bar = FakeWam()
    bar.feature['usb'] = ''     # its list does not say whether it has that input
    start('s', [device('1', inputs=[{'name': 'Sky', 'command': 'Watch'}, {'name': 'HDMI 2'}, {'name': 'eARC'}, {'name': 'TV speakers', 'command': 'Spk'}],
                       commands=[key('Watch', 'InputHDMI1'), key('Spk', 'InputTVSpeakers')]), device('2'), device('3', '127.0.0.9'), device('4', source='assumed'),
                device('5', inputs=[{'name': 'HDMI 1', 'command': 'InputHDMI1'}]),
                device('6', inputs=[{'name': 'HDMI 1', 'command': 'InputHDMI1'}, {'name': 'TV', 'command': 'input:avsource'}])])
    check('everything known', now(power='on', input='eARC', volume=0.09, muted=False, available=True) and now('2', input='InputTV'))
    check('one event connection, with an ID of its own', wait_for(lambda: len(bar.events) == 1, 3) and 'mobileUUID: ' in bar.heads[0])
    check('nobody at the other address: not available', now('3', available=False, power='unknown'))
    check('a device that does not want it is not reported', '4' not in hub.reports[-1][1])
    t = time.time()
    bar.set('volume', 40, 'Volume')
    check('its own remote: seen (%.1f s)' % (time.time() - t), now(volume=0.4, wait=2))
    bar.set('mute', True, 'Mute')
    check('mute', now(muted=True))
    bar.set('function', 'hdmi1', 'Func')
    check('input, under its name on the Hub', now(input='Sky') and now('2', input='InputHDMI1'))
    bar.set('function', 'bt', 'Func')
    check('an input that is not in the list: unknown', now(input=None) and now('2', input='InputBluetooth'))
    n = bar.methods().count('GetPlayStatus')
    check('GetPlayStatus never on another input than Wi-Fi', n == 0)
    bar.playstatus = 'play'
    bar.set('function', 'wifi', 'Func')
    check('Wi-Fi: playing', now(playing='playing') and now('2', input='InputWiFi'))
    bar.set('function', 'optical', 'Func')
    ok = now(input='eARC', playing=None)
    bar.set('function', 'wifiidle', 'Func')
    check('Wi-Fi by another name: the same', ok and now(playing='playing') and now('2', input='InputWiFi'))
    bar.set('mode', 'hdmitvspeaker', 'SpeakerStatus')
    check('TV speakers: that counts, not the input', now(input='TV speakers') and now('2', input='InputTVSpeakers'))
    send('InputTV')
    check('and back', now(input='eARC', playing=None))
    # the input it is on already: a HW-Q900T does not answer then
    bar.same_silent = True
    check('InputHDMI1', send('InputHDMI1') is True and now('5', input='HDMI 1'))
    t = time.time()
    check('again: answered at once, and not sent', send('InputHDMI1') is True and send.took < 0.3 and bar.sets(t) == [])
    bar.silent.add('GetFunc')
    threading.Timer(0.4, bar.silent.remove, ['GetFunc']).start()
    t = time.time()
    check('no answer to the look: it looks once more', send('InputHDMI1') is True and send.took < 1.5 and bar.sets(t) == [])
    r = send('InputUSB')
    bar.set('function', 'usb', 'Func')
    time.sleep(0.3)
    ok = send('InputUSB')
    bar.set('function', 'hdmi1', 'Func')
    time.sleep(0.3)
    check('an input that did nothing, worked, did nothing: not stored', says(r, 'did not switch') and ok is True
          and says(send('InputUSB'), 'did not switch') and 'usb' not in missing())
    bar.function = 'optical'    # its event got lost
    check('not on it any more: sent', send('InputHDMI1') is True and bar.function == 'hdmi1')
    # with the TV off that soundbar goes to the TV speakers by itself, and stays on its input
    bar.set('mode', 'hdmitvspeaker', 'SpeakerStatus')
    check('TV speakers that are not in the list: the input it is on', now('2', input='InputTVSpeakers') and now('5', input='HDMI 1'))
    check('in the list as input:avsource', now('6', input='TV'))
    t = time.time()
    check('the same input is sent then', send('InputHDMI1') is True and ('SetFunc', {'function': 'hdmi1'}) in bar.sets(t))
    bar.set('mode', 'normal', 'SpeakerStatus')
    bar.set('powerStatus', 0, 'PowerStatus')
    check('off', now(power='off'))
    t = time.time()
    send('InputHDMI1')
    check('off, on the same input: sent, it switches the soundbar on', ('SetFunc', {'function': 'hdmi1'}) in bar.sets(t))
    bar.set('powerStatus', 1, 'PowerStatus')
    time.sleep(0.3)     # it knows, and JUST_ON_MS is not over
    t = time.time()
    send('InputHDMI1')
    check('just switched on: sent', ('SetFunc', {'function': 'hdmi1'}) in bar.sets(t))
    time.sleep(1)
    t = time.time()
    check('later: not sent', now(power='on', input='Sky') and send('InputHDMI1') is True and bar.sets(t) == [])
    bar.same_silent = False
    check('back to the TV input', send('InputTV') is True and now(input='eARC') and now('5', input=None))
    bar.set('powerStatus', 0, 'PowerStatus')
    check('off by its own remote', now(power='off', input=None, volume=None))
    bar.volume = 17
    bar.set('powerStatus', 1, 'PowerStatus')
    check('on again: all is read', now(power='on', volume=0.17))
    # a lost connection
    n = bar.conns
    bar.volume = 18
    bar.drop()
    check('lost connection: a new one, and all is read', now(volume=0.18, wait=4) and bar.conns > n and len(bar.events) == 1)
    bar.volume = 19     # an event got lost
    check('read now and then as well', now(volume=0.19, wait=6))
    time.sleep(1)
    n = bar.conns
    bar.events.clear()  # the connection is dead, and nobody closed it
    bar.volume = 21
    check('a dead event connection: a new one', now(volume=0.21, wait=6) and wait_for(lambda: len(bar.events) == 1, 3))
    bar.set('volume', 22, 'Volume')
    check('with events again', now(volume=0.22, wait=1.5))
    bar.set('volume', 150, 'Volume')
    check('a volume that is none: unknown', now(volume=None, power='on'))
    bar.set('volume', 19, 'Volume')
    # it is busy for a while
    bar.silent.add('GetVolume')
    check('no answer about the volume: unknown', now(volume=None, power='on', wait=12))
    bar.silent.remove('GetVolume')
    check('but it stays a function of the soundbar', 'wam.volume r' in caps() and now(volume=0.19, wait=6) and send('VolumeUp') is True)
    bar.volume = 19
    # Wi-Fi for a moment only
    t = time.time()
    p.send('InputWiFi', config=send.cfg, id='a')
    p.send('InputHDMI1', config=send.cfg, id='b')
    check('two inputs in a row', now(input='Sky', wait=5))
    time.sleep(1)
    late = [m for x, m, _, _ in bar.calls if x > t]
    check('no GetPlayStatus after the second', 'GetPlayStatus' not in late[len(late) - late[::-1].index('SetFunc'):])
    r, t = send('InputHDMI2'), time.time()
    check('no report after a command has the old input', r is True and now(input='HDMI 2') and not [s for at, s in hub.reports if at > t and s['1']['input'] == 'eARC'])
    # the Hub loses its network, and meanwhile the soundbar goes to standby
    open(DOWN, 'w').close()
    bar.stop()
    check('no network: not available', now(power='unknown', available=False, wait=6))
    os.unlink(DOWN)
    check('network again: off', now(power='off', available=True, wait=12))
    bar.start()
    check('on', now(power='on', wait=12))
    # off the network
    bar.stop()
    check('it closes its port: off', now(power='off', available=True, wait=4))
    bar.start()
    check('and it is back', now(power='on', input='HDMI 2', wait=6))
    # it closes each event connection at once
    time.sleep(3.2)     # the last one lived long
    n, end = len(bar.heads), time.time() + 5
    while time.time() < end:
        if bar.events:
            bar.drop()
        time.sleep(0.05)
    n = len(bar.heads) - n
    check('tried less and less often (%d connections in 5 s)' % n, 2 <= n <= 6)
    # without events
    hub.devices[:] = []
    check('no device wants the state: no connection stays open', wait_for(lambda: not bar.events, 5))
    ident = [h for h in bar.heads if 'mobileUUID' in h]
    check('the same ID every time', len({h.split('mobileUUID: ')[1][:36] for h in ident}) == 1)
    bar.stop()
    stop()
    # only UPnP
    class Dev: volume, mute = 5, False
    dev = Dev()
    upnp = FakeUpnp(dev)
    start('s2', [device('1')])
    check('only UPnP: volume and mute, power unknown', now(available=True, power='unknown', input=None, volume=0.05, muted=False, wait=10))
    check('Volume, MuteOn, VolumeUp', send('Volume', value=7) is True and send('VolumeUp') is True and dev.volume == 8 and send('MuteToggle') is True and dev.mute)
    check('reported', now(volume=0.08, muted=True))
    check('the rest: said', says(send('InputTV'), 'Only volume and mute') and says(send('PowerOn'), 'Only volume and mute') and says(send('uic:GetLed'), 'Only volume'))
    upnp.stop()
    check('gone: off', now(power='off', wait=8))
    stop()


def finding():
    bar = FakeWam()
    start('f')
    st = pair(host=HOST)
    check('found and checked', st and st['ok'] and all(w in st['message'] for w in ('HW-Q90R', 'power', 'volume', 'inputs (TV, HDMI 1, HDMI 2, Bluetooth, Wi-Fi, TV speakers)', 'equalizer', 'live state', 'infrared')))
    check('nothing was set, no play status asked', bar.sets() == [] and 'GetPlayStatus' not in bar.methods())
    bar.silent |= {'GetRearLevel'}
    check('an input its list says no to: one try is enough', missing() == [''] and send('InputAux') is not True and missing() == ['aux'])
    check('what it does not have is forgotten by a new check', pair(host=HOST)['ok'] and missing() == [''] and 'wam.rear n' in caps())
    p.clear_status()
    p.send('pair', 'start_pair', timeout_s=30, host=HOST)
    time.sleep(0.15)
    p.send('pair', 'start_pair', timeout_s=30, host=HOST)
    time.sleep(0.1)
    st = p.status(20)
    check('pressed twice: one good answer', st and st['ok'] and 'HW-Q90R' in st['message'])
    bar.powerStatus = 0
    st = pair(host=HOST)
    check('switched off: said', st and not st['ok'] and 'Switch the soundbar on' in st['message'])
    bar.powerStatus = 1
    # set by its name: the name server is slow, or does not answer
    bar.silent = set()
    slow, dead = {'host': 'slow-1.test'}, {'host': 'dead.test'}
    t = time.time()
    p.send('Volume', value=14, config=slow, id='s')
    p.send('MuteOn', config=dead, id='d')
    check('names are looked up: a command to another soundbar does not wait (%s)' % send('MuteOff'), send.took < 0.3 and send('Volume', value=13) is True and send.took < 0.3)
    r = wait_for(lambda: bar.volume == 14, 4)
    check('then the one with the slow name (%.1f s)' % (time.time() - t), r and 1 < time.time() - t < 3)
    send.cfg = dead
    r = send('MuteOff')
    check('a name nobody answers for: said (%.1f s)' % send.took, isinstance(r, str) and send.took < 6)
    send.cfg = {'host': HOST}
    c = busy(1)
    check('no processor time for it (%d %%)' % (100 * c), c < 0.2)
    # it was just switched on, and says nothing for a moment
    bar.silent = {'SetSoundMode', 'GetEQBass', 'GetFeature'}
    threading.Timer(1.2, lambda: setattr(bar, 'silent', {'SetSoundMode'})).start()
    send('PowerOff')
    stop()
    start('f0')
    threading.Timer(0.1, lambda: setattr(bar, 'powerStatus', 1)).start()
    time.sleep(0.2)
    st = pair(host=HOST)
    check('silent right after power on: asked again, nothing is missing', st['ok'] and 'inputs (TV' in st['message'] and 'wam.bass r' in caps() and 'wam.feature r' in caps())
    # new firmware
    bar.silent = {'SetSoundMode'}
    stop()
    bar.version = 'HW-Q90RWWB-1013.0'
    start('f', [device('1')])
    check('new firmware: checked again', wait_for(lambda: '1013.0' in caps() and 'wam.rear r' in caps(), 8))
    bar.stop()
    st = pair(host=HOST)
    check('nothing there: said', st and not st['ok'] and 'No soundbar at this address' in st['message'])
    # a TV at the address
    body = {'device': {'type': 'Samsung SmartTV', 'modelName': 'QE65Q90R'}}

    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.end_headers()
            self.wfile.write(json.dumps(body).encode())

        def log_message(self, *a):
            pass
    tv = http.server.ThreadingHTTPServer((HOST, 8001), H)
    threading.Thread(target=tv.serve_forever, daemon=True).start()
    st = pair(host=HOST)
    check('a TV: said', st and not st['ok'] and 'Smart TV plugin' in st['message'])
    tv.shutdown()
    tv.server_close()

    out = subprocess.run([BIN, '--probe', HOST], env=dict(os.environ, HARMONY_PLUGIN_DATA=os.path.join(WORK, 'probe')), capture_output=True, text=True)
    check('--probe with nothing there', out.returncode == 1 and 'No soundbar answers' in out.stdout)
    bar.start()
    n = len(bar.calls)
    out = subprocess.run([BIN, '--probe', HOST], env=dict(os.environ, HARMONY_PLUGIN_DATA=os.path.join(WORK, 'probe')), capture_output=True, text=True)
    check('--probe', out.returncode == 0 and all(w in out.stdout for w in ('Model: HW-Q90R', 'WAM (56001)', 'WAM: read, setting not tried; optical', '1=POP')))
    check('nothing private in it, and nothing set', not any(w in out.stdout for w in (HOST, 'AA:BB', 'Living')) and all(m.startswith('Get') for _, m, _, _ in bar.calls[n:]))
    print(out.stdout)
    bar.stop()

    # searching
    class Dev: volume, mute = 5, False
    a = FakeUpnp(Dev(), 9197, 19900, name='HW-Q90R')
    a.srv, old = None, a.srv
    st = pair()
    check('a search finds nobody: said', st and not st['ok'] and 'No soundbar found' in st['message'])
    a.srv = old
    b = FakeUpnp(Dev(), 9197, host='127.0.0.2', name='QE65Q90R')
    a.others = [('127.0.0.2', 9197, '/dmr')]
    bar.start()
    st = pair()
    check('one soundbar beside a TV: its address is filled in', st and st['ok'] and st.get('config', {}).get('host') == HOST and 'HW-Q90R' in st['message'])
    b.name = 'HW-S801D'
    st = pair()
    check('two: named', st and not st['ok'] and HOST in st['message'] and '127.0.0.2 (HW-S801D)' in st['message'] and 'config' not in st)
    a.stop()
    bar.stop()
    bar2 = FakeUpnp(Dev(), 9197)
    st = pair(host=HOST)
    check('only UPnP: said', st and st['ok'] and 'Only volume and mute' in st['message'])
    bar2.stop()
    stop()


def switched(power, tv='3', linked=('1',)):
    """The Hub tells that the linked TV went on or off"""
    hub_event(p, 'device_state', type='device_state', seq=91, ts=1764770004,
              devices=[{'device': tv, 'linkedTo': list(linked), 'source': 'plugin', 'available': True, 'power': power, 'commands': {'PowerOn': {}}, 'age': 0}])


def events():
    bar = FakeWam()
    start('e', [device('1')])
    check('on', now(power='on', input='InputTV'))
    t = time.time()
    # its port is closed in standby. After some tries it is looked for only every 30 s
    bar.stop()
    check('off', now(power='off', wait=8))
    time.sleep(9)
    bar.start()
    time.sleep(1.5)
    switched('on')
    at = time.time()
    check('the linked TV went on: found (%.1f s)' % (time.time() - at), now(power='on', volume=0.09, wait=2.5))
    # an infrared command that the soundbar missed
    time.sleep(2)
    n, at = len(hub.reports), time.time()
    hub_event(p, 'command_sent', device='1', command='PowerOff', transport='ir', action='tap', power='off')
    time.sleep(4)
    got = [round(x - at, 1) for x, _ in hub.reports[n:]]
    check('PowerOff that did nothing: "on" once more, after 2 to 3 s %s' % got, len(got) == 1 and 2 <= got[0] <= 3.2)
    n = len(hub.reports)
    hub_event(p, 'command_sent', device='1', command='Hdmi1', transport='ir', action='tap', input='InputHDMI1')
    time.sleep(0.4)
    bar.function = 'hdmi1'      # and its event got lost
    check('an input command by infrared', now(input='InputHDMI1', wait=2.5))
    check('it only reads', not bar.sets(t))
    bar.stop()
    stop()


p = None
try:
    for name, part in (('commands', commands), ('sound', sound), ('state', state), ('finding', finding), ('events', events)):
        if PART == name or (not PART and part != events):  # events: built with the real times
            part()
finally:
    if p and p.proc.poll() is None:
        p.stop()
if failures and hub.reports:
    print(hub.reports[-1][1])
print('samsung-soundbar%s: %s' % (' ' + PART if PART else '', 'all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
