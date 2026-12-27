#!/usr/bin/env python3
"""sonos-upnp in a fake Sonos household: four speakers on 127.0.0.1 (each its own port), their
group layout, discovery (SSDP answered on 127.0.0.1:19900) and My Sonos favourites. The plugin
is built with -DSONOS_TIMEOUT_MS=1000 -DSSDP_ADDR='"127.0.0.1"' -DSSDP_PORT=19900
-DSSDP_WAIT_MS=600 -DSONOS_ADD_TIMEOUT_MS=5000 -DSTEP_TTL_MS=1200. Usage: test_household.py <bin> <work>"""
import html, http.server, os, re, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
SSDP_PORT = 19900
lock = threading.Lock()

# Favourites: a stream (plays at once; its URI has an &), a playlist (plays through the queue),
# then fillers so that 'Deep Cuts' is on the second page of a search by name
FAVS = [('Radio One', 'x-sonosapi-stream:s123?sid=254&flags=8224&sn=0', 'object.item.audioItem.audioBroadcast'),
        ('Chill Mix', 'x-rincon-cpcontainer:1006206cspotify%3aplaylist%3a0abc?sid=12&flags=8300&sn=1',
         'object.container.playlistContainer')]
FAVS += [('Filler %d' % i, 'x-sonosapi-radio:f%d?sid=254' % i, 'object.item') for i in range(9)]
FAVS += [('Deep Cuts', 'x-sonosapi-radio:deep?sid=254&flags=1', 'object.item'),
         ('Sam’s Mix', 'x-sonosapi-radio:sam?sid=254', 'object.item'),
         ('Long One', 'x-sonosapi-radio:' + 'l' * 2000, 'object.item')]


class Speaker:
    def __init__(self, uuid, name, invisible=False):
        self.uuid, self.name, self.invisible = uuid, name, invisible
        self.calls, self.hist, self.raw = [], [], []  # hist and raw: every call, kept by take()
        self.volume, self.mute, self.state, self.mode = 24, 0, 'PLAYING', 'NORMAL'
        self.bass, self.sleep, self.fault = -1, '', {}  # fault: action -> UPnP error code
        self.coordinator = True                         # refuses transport commands when False
        self.queue, self.add_s = ['old 1', 'old 2'], 0   # add_s: how long adding to the queue takes
        self.srv = None
        self.start()

    def start(self):
        spk = self

        class H(http.server.BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get('Content-Length', 0))).decode()
                action = self.headers.get('SOAPACTION', '').strip('"').split('#')[-1]
                args = dict(re.findall(r'<(\w+)>([^<]*)</\1>', body))
                code, out = spk.answer(action, args, body)
                if code == 200:
                    data = ('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:%sResponse>'
                            '%s</u:%sResponse></s:Body></s:Envelope>' % (action, out, action))
                else:
                    data = ('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><s:Fault>'
                            '<faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError '
                            'xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>%d</errorCode></UPnPError></detail>'
                            '</s:Fault></s:Body></s:Envelope>' % out)
                data = data.encode()
                self.send_response(code)
                if len(data) > 1000:  # as a real Sonos: large answers chunked (here 1000 bytes, mid-attribute)
                    self.send_header('Transfer-Encoding', ' Chunked')  # spacing and case are free
                    self.send_header('Connection', 'close')
                    self.end_headers()
                    body, tail = data[:-6], data[-6:]  # the last chunk starts inside </s:Envelope>
                    for part in [body[i:i + 1000] for i in range(0, len(body), 1000)] + [tail]:
                        self.wfile.write(b'%x\r\n%s\r\n' % (len(part), part))
                    self.wfile.write(b'0\r\n\r\n')
                    self.wfile.flush()
                    time.sleep(1.5)  # the answer is complete before the speaker closes the connection
                    return
                self.send_header('Content-Length', str(len(data)))
                self.send_header('Connection', 'close')
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, *a):
                pass

        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
        self.srv.daemon_threads = True
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def stop(self):
        self.srv.shutdown()
        self.srv.server_close()

    def answer(self, action, a, body):
        if action == 'AddURIToQueue':
            time.sleep(self.add_s)
        with lock:
            if action == 'GetZoneGroupState':
                return 200, '<ZoneGroupState>%s</ZoneGroupState>' % html.escape(topology())
            self.calls.append((action, a))
            self.hist.append((action, a))
            self.raw.append(body)
            if action in self.fault:
                return 500, self.fault[action]
            if action in ('Play', 'Pause', 'Next', 'Seek', 'SetPlayMode', 'ConfigureSleepTimer') and not self.coordinator:
                return 500, 800
            if action == 'SetRelativeVolume':
                self.volume = max(0, min(100, self.volume + int(a['Adjustment'])))
                return 200, '<NewVolume>%d</NewVolume>' % self.volume
            if action == 'SetRelativeGroupVolume':
                return 200, '<NewVolume>%d</NewVolume>' % (40 + int(a['Adjustment']))
            if action == 'SetVolume':
                self.volume = int(a['DesiredVolume'])
            if action == 'GetGroupMute':  # as a real Sonos: CurrentMute, not CurrentGroupMute
                return 200, '<CurrentMute>%d</CurrentMute>' % self.mute
            if action == 'SetGroupMute':
                self.mute = int(a['DesiredMute'])
            if action == 'GetTransportInfo':
                return 200, '<CurrentTransportState>%s</CurrentTransportState>' % self.state
            if action == 'AddURIToQueue':
                self.queue += ['new 1', 'new 2', 'new 3']
                return 200, ('<FirstTrackNumberEnqueued>%d</FirstTrackNumberEnqueued><NumTracksAdded>3</NumTracksAdded>'
                             '<NewQueueLength>%d</NewQueueLength>' % (len(self.queue) - 2, len(self.queue)))
            if action == 'RemoveTrackRangeFromQueue':
                i = int(a['StartingIndex']) - 1
                del self.queue[i:i + int(a['NumberOfTracks'])]
            if action == 'ConfigureSleepTimer' and a.get('NewSleepTimerDuration', '') >= '24':
                return 500, 402
            if action == 'GetPositionInfo':
                return 200, '<TrackDuration>0:05:00</TrackDuration><RelTime>0:01:00</RelTime>'
            if action == 'GetTransportSettings':
                return 200, '<PlayMode>%s</PlayMode><RecQualityMode>NOT_IMPLEMENTED</RecQualityMode>' % self.mode
            if action == 'SetPlayMode':
                self.mode = a['NewPlayMode']
            if action == 'GetRemainingSleepTimerDuration':
                return 200, '<RemainingSleepTimerDuration>%s</RemainingSleepTimerDuration>' % self.sleep
            if action == 'ConfigureSleepTimer':
                self.sleep = a.get('NewSleepTimerDuration', '')
            if action == 'GetBass':
                return 200, '<CurrentBass>%d</CurrentBass>' % self.bass
            if action == 'SetBass':
                self.bass = int(a['DesiredBass'])
            if action == 'Browse':
                return 200, browse(int(a['StartingIndex']), int(a['RequestedCount']))
            return 200, ''


def fav_md(title, cls):
    return ('<DIDL-Lite xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/" '
            'xmlns:r="urn:schemas-rinconnetworks-com:metadata-1-0/" xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/">'
            '<item id="x"><dc:title>%s</dc:title><upnp:class>%s</upnp:class></item></DIDL-Lite>' % (html.escape(title), cls))


def browse(start, count):
    items, n = '', len(FAVS[start:start + count])
    for title, uri, cls in FAVS[start:start + count]:
        md = fav_md(title, cls)
        items += ('<item id="FV:2/%d" parentID="FV:2" restricted="false"><dc:title>%s</dc:title>'
                  '<upnp:class>object.itemobject.item.sonos-favorite</upnp:class><r:ordinal>%d</r:ordinal>'
                  '<res protocolInfo="x:*:*:*">%s</res><r:type>instantPlay</r:type><r:resMD>%s</r:resMD></item>'
                  % (start, html.escape(title), start, html.escape(uri), html.escape(md)))
        start += 1
    didl = ('<DIDL-Lite xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/" '
            'xmlns:r="urn:schemas-rinconnetworks-com:metadata-1-0/" xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/">'
            '<itemGroup><dc:title>%s</dc:title></itemGroup>%s</DIDL-Lite>' % (html.escape(FAVS[1][0]), items))
    return ('<Result>%s</Result><NumberReturned>%d</NumberReturned><TotalMatches>%d</TotalMatches><UpdateID>1</UpdateID>'
            % (html.escape(didl), n, len(FAVS)))


LR = Speaker('RINCON_LR01400', 'Living Room')
KL = Speaker('RINCON_KL01400', 'Kitchen')
KR = Speaker('RINCON_KR01400', 'Kitchen', invisible=True)  # the other speaker of the Kitchen pair
OF = Speaker('RINCON_OF01400', 'Sam’s Office')
ALL = [LR, KL, KR, OF]
groups = [(LR, [LR, KL, KR]), (OF, [OF])]


def topology():
    out = ''
    for coord, members in groups:
        out += '<ZoneGroup Coordinator="%s" ID="%s:1">' % (coord.uuid, coord.uuid)
        for m in members:
            out += ('<ZoneGroupMember UUID="%s" Location="http://127.0.0.1:%d/xml/device_description.xml" '
                    'ZoneName="%s" Icon="" Configuration="1" SoftwareVersion="85.0"%s/>'
                    % (m.uuid, m.port, html.escape(m.name), ' Invisible="1"' if m.invisible else ''))
        out += '</ZoneGroup>'
    return ('<ZoneGroupState><ZoneGroups>%s</ZoneGroups><VanishedDevices><Device UUID="RINCON_GONE" '
            'ZoneName="Garage" Location="http://127.0.0.2:1400/x"/></VanishedDevices></ZoneGroupState>' % out)


# SSDP: answers each M-SEARCH for ZonePlayer with every speaker (when ssdp_on)
ssdp_on = [True]
ssdp_seen = [0]
udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
udp.bind(('127.0.0.1', SSDP_PORT))


def ssdp():
    while True:
        try:
            data, peer = udp.recvfrom(2048)
        except OSError:
            return
        if b'M-SEARCH' not in data or b'ZonePlayer' not in data:
            continue
        ssdp_seen[0] += 1
        if not ssdp_on[0]:
            continue
        for s in [x for x in ALL if x.srv]:
            udp.sendto(('HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age = 1800\r\nEXT:\r\n'
                        'LOCATION: http://127.0.0.1:%d/xml/device_description.xml\r\nSERVER: Linux UPnP/1.0 Sonos/85.0\r\n'
                        'ST: urn:schemas-upnp-org:device:ZonePlayer:1\r\nUSN: uuid:%s::urn:schemas-upnp-org:device:'
                        'ZonePlayer:1\r\n\r\n' % (s.port, s.uuid)).encode(), peer)


threading.Thread(target=ssdp, daemon=True).start()


def take():
    with lock:
        out = {s.name + ('*' if s.invisible else ''): [a for a, _ in s.calls] for s in ALL}
        for s in ALL:
            s.calls = []
    return {k: v for k, v in out.items() if v}


def settle(t=0.5):
    time.sleep(t)
    return take()


def last_args(spk, action):
    with lock:
        for a, args in reversed(spk.hist):
            if a == action:
                return args
    return {}


p = Plugin(BIN, WORK, 'sonos-upnp')
room = {'host': 'Kitchen'}
try:
    # Room name: found by discovery, volume to the speaker, transport to its group's coordinator
    p.send('VolumeUp', config=room)
    check('room name -> discovery, volume to that room\'s speaker', settle(1.5) == {'Kitchen': ['SetRelativeVolume']})
    check('room name -> found through SSDP', ssdp_seen[0] >= 1)
    p.send('Play', config=room)
    check('Play in a grouped room -> to the group coordinator', settle() == {'Living Room': ['Play']})
    ssdp_n = ssdp_seen[0]
    p.send('Next', config={'host': '127.0.0.1', 'port': KL.port})
    check('IP of a group member -> Next to the coordinator', settle() == {'Living Room': ['Next']})
    p.send('Pause', config={'host': 'Sam’s Office'})
    check('room name with an entity in the layout -> its speaker', settle() == {'Sam’s Office': ['Pause']})
    p.send('Pause', config={'host': "sam's office"})
    check('room name typed with a plain apostrophe -> found', settle() == {'Sam\u2019s Office': ['Pause']})
    p.send('Pause', config={'host': 'kitchen'})
    check('room name in other case -> found', settle() == {'Living Room': ['Pause']})
    check('layout cached -> no new discovery', ssdp_seen[0] == ssdp_n)
    p.send('Play', config={'host': 'Garage Room'})
    check('unknown room -> logged, nothing sent', not settle() and p.logged("no room named 'Garage Room'"))

    # Group volume
    gv = dict(room, group_volume=True)
    p.send('VolumeUp', config=gv)
    check('group_volume -> snapshot, then relative group volume on the coordinator',
          settle() == {'Living Room': ['SnapshotGroupVolume', 'SetRelativeGroupVolume']})
    p.send('MuteToggle', config=gv)
    check('group_volume MuteToggle -> group mute', settle() == {'Living Room': ['GetGroupMute', 'SetGroupMute']}
          and LR.mute == 1)
    p.send('MuteToggle', config=gv)
    settle()
    check('group_volume MuteToggle again -> unmuted', LR.mute == 0)

    # max_volume
    cap = dict(room, max_volume=25)
    p.send('SetVolume', value=24, config=cap)
    settle()
    p.send('VolumeUp', config=cap)
    c = settle()
    check('max_volume 25 at 24 -> up by 1 only', c == {'Kitchen': ['SetRelativeVolume']} and KL.volume == 25)
    p.send('VolumeUp', config=cap)
    check('max_volume reached -> nothing sent', settle() == {})
    p.send('VolumeUp', config=dict(cap, group_volume=True))
    check('max_volume: the room\'s volume is not taken for the group\'s',
          settle().get('Living Room', [])[:2] == ['SnapshotGroupVolume', 'SetRelativeGroupVolume'])
    p.send('SetVolume', value=30, config=room)
    settle()
    KL.volume = 33  # changed in the Sonos app: the plugin's last known volume is out of date
    p.send('VolumeUp', config=dict(room, max_volume=31, volume_step=1))
    c = settle()
    check('over max_volume -> set back to it (%d)' % KL.volume, KL.volume == 31 and c == {'Kitchen': ['SetRelativeVolume', 'SetVolume']})
    p.send('SetVolume', value=80, config=cap)
    settle()
    check('SetVolume 80 with max_volume 25 -> 25', KL.volume == 25)
    p.send('VolumeDown', config=cap)
    check('max_volume does not hold back VolumeDown', settle() == {'Kitchen': ['SetRelativeVolume']})

    # Favourites
    p.send('Favorite1', config=room)
    c = settle()
    check('Favorite1 (a stream) -> Browse, then set on the coordinator and play',
          c == {'Kitchen': ['Browse'], 'Living Room': ['SetAVTransportURI', 'Play']})
    with lock:
        raw = [b for b in LR.raw if 'SetAVTransportURI' in b][-1:]
    check('stream URI sent XML escaped once', any('sid=254&amp;flags=8224&amp;sn=0</CurrentURI>' in b for b in raw))
    check('stream metadata sent as escaped DIDL', any('<CurrentURIMetaData>&lt;DIDL-Lite' in b for b in raw))
    take()
    p.send('Favorite:chill mix', config=room)
    c = settle()
    check('Favorite:<name> (a playlist) -> played through the queue', c == {
        'Kitchen': ['Browse'], 'Living Room': ['AddURIToQueue', 'RemoveTrackRangeFromQueue', 'SetAVTransportURI', 'Seek', 'Play']}
        and LR.queue == ['new 1', 'new 2', 'new 3'])
    LR.fault['AddURIToQueue'] = 804
    p.send('Favorite:chill mix', config=room)
    check('a playlist the speaker refuses -> the old queue stays', 'Play' not in settle().get('Living Room')
          and len(LR.queue) == 3)
    del LR.fault['AddURIToQueue']
    LR.queue, LR.add_s = [], 1.6
    p.send('Favorite:chill mix', config=room)
    time.sleep(0.2)
    for _ in range(3):
        p.send('VolumeUp', config=room)
    c = settle(2.4)
    check('a playlist that takes longer than another request -> played; an empty queue needs no clearing',
          c.get('Living Room') == ['AddURIToQueue', 'SetAVTransportURI', 'Seek', 'Play'])
    check('volume steps from long before -> dropped, no jump', 'SetRelativeVolume' not in c.get('Kitchen', []))
    LR.add_s = 0
    p.send('VolumeUp', config=room)
    check('and the next one counts', settle() == {'Kitchen': ['SetRelativeVolume']})
    p.send('Favorite:chill mix', config=room)
    settle()
    with lock:
        add = [b for b in LR.raw if 'AddURIToQueue' in b][-1:]
    check('queue metadata sent exactly as in My Sonos (chunked Browse answer joined)', add and
          '<EnqueuedURIMetaData>%s</EnqueuedURIMetaData>' % html.escape(
              fav_md('Chill Mix', 'object.container.playlistContainer')) in add[0])
    check('queue playback -> the coordinator\'s own queue',
          last_args(LR, 'SetAVTransportURI').get('CurrentURI') == 'x-rincon-queue:RINCON_LR01400#0')
    take()
    p.send('Favorite:Deep Cuts', config=room)
    c = settle()
    check('favourite on the second page -> two Browses', c.get('Kitchen') == ['Browse', 'Browse']
          and c.get('Living Room') == ['SetAVTransportURI', 'Play'])
    p.send('Favorite', value=40, config=room)
    check('favourite 40 of 12 -> logged', not settle().get('Living Room') and p.logged('no favourite 40'))
    p.send('Favorite:Nope', config=room)
    check('unknown favourite name -> logged', not settle().get('Living Room') and p.logged("no favourite named 'Nope'"))
    p.send('Favorite:', config=room)
    check('Favorite: with no name -> logged, no Browse', settle() == {} and p.logged('needs a name'))
    p.send('Join:', config=room)
    check('Join: with no room -> logged, nothing sent', settle() == {} and p.logged('Join: refused: it needs a name'))
    p.send("Favorite:sam's mix", config=room)
    check('favourite typed with a plain apostrophe -> found', settle().get('Living Room') == ['SetAVTransportURI', 'Play'])
    p.send('Favorite:Long One', config=room)
    check('a favourite too long to keep -> logged, not sent cut off', not settle().get('Living Room') and p.logged('too long'))

    # Inputs
    p.send('LineIn', config=room)
    c = settle()
    check('LineIn -> the room\'s own line-in on the coordinator', c == {'Living Room': ['SetAVTransportURI', 'Play']}
          and last_args(LR, 'SetAVTransportURI').get('CurrentURI') == 'x-rincon-stream:RINCON_KL01400')
    take()
    p.send('TV', config={'host': 'Sam’s Office'})
    settle()
    p.send('TV', config={'host': 'Sam’s Office'})
    time.sleep(0.5)
    check('TV -> home theatre input', last_args(OF, 'SetAVTransportURI').get('CurrentURI') == 'x-sonos-htastream:RINCON_OF01400:spdif')
    take()

    # Grouping
    p.send('Join:Sam’s Office', config=room)
    time.sleep(0.5)
    check('Join:<room> -> this speaker follows that group\'s coordinator',
          last_args(KL, 'SetAVTransportURI').get('CurrentURI') == 'x-rincon:RINCON_OF01400')
    take()
    p.send('Join:Living Room', config=room)
    check('Join a room already in the group -> nothing sent', settle() == {} and p.logged('already grouped'))
    p.send('Leave', config=room)
    check('Leave -> standalone', settle() == {'Kitchen': ['BecomeCoordinatorOfStandaloneGroup']})
    p.send('GroupAll', config={'host': 'Sam’s Office'})
    c = settle(0.8)
    check('GroupAll -> every other visible room joins (not the hidden pair speaker)',
          c == {'Living Room': ['SetAVTransportURI'], 'Kitchen': ['SetAVTransportURI']}
          and last_args(LR, 'SetAVTransportURI').get('CurrentURI') == 'x-rincon:RINCON_OF01400')

    was, groups[:] = groups[:], [(KL, [KL, KR]), (LR, [LR]), (OF, [OF])]  # changed in the app a moment ago
    LR.fault['SetAVTransportURI'] = 800
    p.send('GroupAll', config=room)
    check('GroupAll, one room refuses -> the next one still joins', settle(0.8) ==
          {'Living Room': ['SetAVTransportURI'], 'Sam’s Office': ['SetAVTransportURI']})
    del LR.fault['SetAVTransportURI']
    LR.stop()
    p.send('GroupAll', config=room)
    p.send('VolumeUp', config=room)
    c = settle(0.8)
    check('GroupAll, one room is off -> the next one still joins, waiting keys go on', c ==
          {'Sam’s Office': ['SetAVTransportURI'], 'Kitchen': ['SetRelativeVolume']} and p.logged('Living Room did not join'))
    LR.start()
    groups[:] = was
    p.send('Leave', config=room)  # reads the layout again
    settle()

    # Play modes, sleep timer, sound
    LR.mode = 'NORMAL'
    p.send('ShuffleToggle', config=room)
    settle()
    check('ShuffleToggle NORMAL -> SHUFFLE_NOREPEAT', LR.mode == 'SHUFFLE_NOREPEAT')
    for want in ('SHUFFLE', 'SHUFFLE_REPEAT_ONE', 'SHUFFLE_NOREPEAT'):
        p.send('RepeatToggle', config=room)
        settle(0.3)
        check('RepeatToggle -> %s' % want, LR.mode == want)
    p.send('ShuffleToggle', config=room)
    settle()
    check('ShuffleToggle back -> NORMAL', LR.mode == 'NORMAL')
    LR.sleep = ''
    for want in ('0:15:00', '0:30:00', '1:00:00', '1:30:00', ''):
        p.send('SleepTimerCycle', config=room)
        settle(0.3)
        check('SleepTimerCycle -> %r' % want, LR.sleep == want)
    p.send('SleepTimer', value=45, config=room)
    settle(0.3)
    check('SleepTimer 45 -> 0:45:00', LR.sleep == '0:45:00')
    p.send('SleepTimer', value=1440, config=room)
    settle(0.3)
    check('SleepTimer 1440 -> 23:59:00, the most Sonos takes', LR.sleep == '23:59:00')
    KL.bass = -1
    p.send('BassUp', config=room)
    settle(0.3)
    p.send('BassUp', config=room)
    settle(0.3)
    check('BassUp twice from -1 -> 1, on the room\'s speaker', KL.bass == 1)
    p.send('SetBass', value=-30, config=room)
    settle(0.3)
    check('SetBass -30 -> clamped to -10', KL.bass == -10)
    KL.fault['GetEQ'] = 402
    p.send('NightModeToggle', config=room)
    c = settle()
    check('NightModeToggle on a speaker without it -> logged once, no retry',
          c == {'Kitchen': ['GetEQ']} and p.logged('does not have it'))

    # A radio stream cannot pause: Stop instead (PowerOff too)
    LR.fault['Pause'] = 701
    p.send('PowerOff', config=room)
    check('PowerOff on a stream -> Pause refused, Stop', settle() == {'Living Room': ['Pause', 'Stop']})
    del LR.fault['Pause']
    LR.fault['Next'] = 711  # e.g. no next track: the group has not changed, so it is not sent again
    p.send('Next', config=room)
    check('a refusal with the group unchanged -> logged, not sent again',
          settle() == {'Living Room': ['Next']} and p.logged('UPnP error 711'))
    del LR.fault['Next']

    # The group changed since the layout was read: the coordinator refuses, the layout is read again
    groups[:] = [(KL, [KL, KR]), (LR, [LR]), (OF, [OF])]
    LR.coordinator = False
    p.send('Next', config=room)
    check('coordinator changed -> refused, layout read again, sent to the new one',
          settle() == {'Living Room': ['Next'], 'Kitchen': ['Next']})
    LR.coordinator = True
    # The same after the plugin worked out the value to set: worked out again, from the step asked for
    groups[:] = [(LR, [LR, KL, KR]), (OF, [OF])]
    KL.coordinator = False
    p.send('SeekForward', config=room)
    c = settle()
    check('coordinator changed at a seek -> 10 s once, not twice (%s)' % last_args(LR, 'Seek').get('Target'),
          c == {'Kitchen': ['GetPositionInfo', 'Seek'], 'Living Room': ['GetPositionInfo', 'Seek']}
          and last_args(LR, 'Seek')['Target'] == '0:01:10')
    KL.coordinator = True
    groups[:] = [(KL, [KL, KR]), (LR, [LR]), (OF, [OF])]
    KL.bass, KL.fault['SetBass'] = 3, 800
    p.send('BassUp', config=room)
    c = settle()
    check('group changed at a bass step -> one step, not two (%s)' % last_args(KL, 'SetBass').get('DesiredBass'),
          c == {'Kitchen': ['GetBass', 'SetBass'] * 2} and last_args(KL, 'SetBass')['DesiredBass'] == '4')
    del KL.fault['SetBass']

    # A speaker set by IP that moved to another address: found again by its ID
    ip = {'host': '127.0.0.1', 'port': OF.port}
    p.send('Play', config=ip)
    settle()
    OF.stop()
    OF.start()
    p.send('Play', config=ip)
    check('speaker moved -> the first command fails', wait_for(lambda: p.logged('not answering'), 3))
    time.sleep(0.3)
    p.send('Play', config=ip)
    c = settle(3.5)
    check('speaker moved -> found by its ID at the new address', c == {'Sam’s Office': ['Play']})

    # The "Find speakers" button
    p.clear_status()
    p.send('pair', 'start_pair')
    st = wait_for(lambda: (p.status(0.1) or {}).get('stage') == 'done' and p.status(0.1), 4)
    check('Find speakers -> rooms listed', st and 'Living Room' in st['message'] and 'Kitchen' in st['message']
          and 'Sam’s Office' in st['message'] and 'Garage' not in st['message'])
    check('Find speakers -> the pair\'s hidden speaker not listed twice', st and st['message'].count('Kitchen') == 1)
    check('Find speakers -> host filled with a room', st and st.get('config', {}).get('host') in
          ('Kitchen', 'Living Room', 'Sam’s Office'))
    ssdp_on[0] = False
    p.clear_status()
    p.send('pair', 'start_pair')
    st = wait_for(lambda: (p.status(0.1) or {}).get('stage') == 'error' and p.status(0.1), 4)
    check('Find speakers, none answer -> error asking for the IP', st and st['ok'] is False and 'IP address' in st['message'])

    check('still running', p.proc.poll() is None)
finally:
    rc = p.stop()
    p.clear_status()
check('stops on SIGTERM', rc == 0)
print('sonos-upnp fake household: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
