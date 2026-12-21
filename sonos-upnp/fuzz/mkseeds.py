import html, json, os, sys
out = sys.argv[1]
def w(name, s): open(os.path.join(out, name), 'wb').write(s.encode() if isinstance(s, str) else s)
def soap(action, body, code=200, chunked=False):
    env = ('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><u:%sResponse>%s'
           '</u:%sResponse></s:Body></s:Envelope>' % (action, body, action))
    if code != 200:
        env = ('<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><s:Fault><faultcode>s:Client'
               '</faultcode><detail><UPnPError><errorCode>%s</errorCode></UPnPError></detail></s:Fault></s:Body></s:Envelope>' % body)
    if chunked:
        b, parts = env, ''
        while b:
            parts += '%x\r\n%s\r\n' % (len(b[:700]), b[:700]); b = b[700:]
        return 'HTTP/1.1 %d OK\r\nTransfer-Encoding: chunked\r\nServer: Sonos\r\n\r\n%s0\r\n\r\n' % (code, parts)
    return 'HTTP/1.1 %d OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s' % (code, len(env), env)
mem = lambda u, n, port, inv='': ('<ZoneGroupMember UUID="%s" Location="http://127.0.0.1:%d/xml/device_description.xml" '
      'ZoneName="%s" Icon="" Configuration="1"%s/>' % (u, port, html.escape(n), ' Invisible="1"' if inv else ''))
topo = ('<ZoneGroupState><ZoneGroups><ZoneGroup Coordinator="RINCON_LR" ID="RINCON_LR:1">%s%s%s</ZoneGroup>'
        '<ZoneGroup Coordinator="RINCON_OF" ID="x">%s</ZoneGroup></ZoneGroups><VanishedDevices><Device UUID="G" '
        'ZoneName="Garage" Location="http://127.0.0.2:1400/x"/></VanishedDevices></ZoneGroupState>'
        % (mem('RINCON_LR', 'Living Room', 1400), mem('RINCON_KL', 'Kitchen', 1401), mem('RINCON_KR', 'Kitchen', 1402, 1),
           mem('RINCON_OF', 'Sam’s Office & Den', 1403)))
w('topo', soap('GetZoneGroupState', '<ZoneGroupState>%s</ZoneGroupState>' % html.escape(topo)))
w('topo_chunked', soap('GetZoneGroupState', '<ZoneGroupState>%s</ZoneGroupState>' % html.escape(topo), chunked=True))
favs = [('Morning Jazz', 'x-sonosapi-stream:s1234?sid=254&flags=8224', 'object.item.audioItem.audioBroadcast'),
        ('Chill Mix', 'x-rincon-cpcontainer:1006206cplaylist?sid=12', 'object.container.playlistContainer'),
        ("Sam's &amp; Mix", 'x-sonos-spotify:track%3a1?sid=12&flags=8224', 'object.item.audioItem.musicTrack')]
items = ''
for i, (t, u, c) in enumerate(favs):
    md = ('<DIDL-Lite xmlns:dc="d" xmlns:upnp="u" xmlns:r="r" xmlns="x"><item id="x"><dc:title>%s</dc:title>'
          '<upnp:class>%s</upnp:class></item></DIDL-Lite>' % (html.escape(t), c))
    items += ('<item id="FV:2/%d" parentID="FV:2" restricted="false"><dc:title>%s</dc:title><upnp:class>object.itemobject.'
              'item.sonos-favorite</upnp:class><r:ordinal>%d</r:ordinal><res protocolInfo="x:*:*:*">%s</res><r:type>'
              'instantPlay</r:type><r:resMD>%s</r:resMD></item>' % (i, html.escape(t), i, html.escape(u), html.escape(md)))
didl = '<DIDL-Lite xmlns:dc="d"><itemGroup><dc:title>G</dc:title></itemGroup>%s</DIDL-Lite>' % items
br = '<Result>%s</Result><NumberReturned>3</NumberReturned><TotalMatches>25</TotalMatches><UpdateID>1</UpdateID>' % html.escape(didl)
w('browse', soap('Browse', br)); w('browse_chunked', soap('Browse', br, chunked=True))
for n, (a, b) in enumerate([('GetPositionInfo', '<Track>1</Track><TrackDuration>0:05:00</TrackDuration><TrackURI>x-sonos-spotify:x?sid=12</TrackURI><RelTime>0:01:00</RelTime>'),
        ('GetTransportInfo', '<CurrentTransportState>PLAYING</CurrentTransportState>'),
        ('GetMediaInfo', '<NrTracks>1</NrTracks><CurrentURI>x-rincon-queue:RINCON_LR#0</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>'),
        ('GetVolume', '<CurrentVolume>22</CurrentVolume>'), ('GetMute', '<CurrentMute>0</CurrentMute>'),
        ('SetRelativeVolume', '<NewVolume>24</NewVolume>'), ('GetTransportSettings', '<PlayMode>SHUFFLE_NOREPEAT</PlayMode>'),
        ('GetRemainingSleepTimerDuration', '<RemainingSleepTimerDuration>0:14:00</RemainingSleepTimerDuration>'),
        ('GetEQ', '<CurrentValue>-3</CurrentValue>'), ('GetBass', '<CurrentBass>4</CurrentBass>'),
        ('AddURIToQueue', '<FirstTrackNumberEnqueued>5</FirstTrackNumberEnqueued><NumTracksAdded>3</NumTracksAdded>')]):
    w('soap%d' % n, soap(a, b))
w('fault', soap('Pause', '701', code=500))
dev = lambda i, src='plugin', first=False: dict({'config': {'host': 'Kitchen', 'port': 1400, 'group_volume': True}} if first else {},
      id=i, name='Sonos {[ "x" \\', plugin='sonos-upnp', stateSource=src,
      powerOnSequence=[{'command': 'x', 'config': {'host': 'wrong'}}], commands=[{'name': 'C1', 'keyCode': 'P:}]"'}],
      **({} if first else {'config': {'host': '192.0.2.10', 'port': 1400}}))
inv = json.dumps({'a': {'b': [{}]}, 'devices': [dev('7'), dev('9', first=True), dev('2', None)], 'commandPorts': 1})
w('inv', 'HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n' + inv)
w('inv_pretty', 'HTTP/1.0 200 OK\r\n\r\n' + json.dumps(json.loads(inv), indent='\t').replace('\n', '\r\n'))
for n, (c, extra) in enumerate([('VolumeUp', {'action': 'press'}), ('Favorite:Chill Mix', {}), ('SetVolume', {'value': 30}),
        ('Join:Kitchen', {}), ('FastForward', {'action': 'repeat'}), ('SleepTimer', {'value': 1439}), ('FastForward', {'action': 'release'}), ('Nope', {})]):
    m = {'id': 'r%d' % n, 'plugin_id': 'sonos-upnp', 'command': c, 'action': 'tap', 'ts': 0, 'host': 'Kitchen',
         'config': {'host': 'Kitchen', 'port': 1400, 'max_volume': 50, 'group_volume': n % 2 == 0}}
    m.update(extra); w('dgram%d' % n, json.dumps(m))
