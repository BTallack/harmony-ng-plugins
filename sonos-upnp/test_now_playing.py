#!/usr/bin/env python3
"""sonos-upnp media metadata in device_state (device_state_media capability, Harmony-NG/harmony-ng#944):
verifies title, artist, album, elapsed, and duration travel on the existing state report datagram
(no separate now_playing datagram, no host field, single playing enum) for Spotify queue tracks
(double-escaped XML), paused/TRANSITIONING/stopped states, seeks, >12 KB TrackMetaData with a long
album-art URL before dc:creator/upnp:album, UTF-8 boundary truncation + C1 control stripping,
TuneIn radio streamContent ("Artist - Title"), pipe-delimited SiriusXM/Sonos Radio streamContent,
ZPSTR_BUFFERING fallback to station name, TV input, offline clear, and multi-speaker rate limiting.
Usage: test_now_playing.py <bin> <work>"""
import html, http.server, json, os, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HUB_PORT = 18090


def serve(port, handler):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def reply(self):
            n = int(self.headers.get('Content-Length') or 0)
            self.rfile.read(n)
            code, body = handler(self.path, self.headers)
            data = body.encode()
            self.send_response(code)
            self.send_header('Content-Length', str(len(data)))
            self.send_header('Connection', 'close')
            self.end_headers()
            try:
                self.wfile.write(data)
            except OSError:
                pass

        do_GET = do_POST = reply

        def log_message(self, *a):
            pass

    srv = http.server.ThreadingHTTPServer(('127.0.0.1', port), H)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def didl(inner):
    return html.escape('<DIDL-Lite xmlns:dc="http://purl.org/dc/elements/1.1/" '
                       'xmlns:upnp="urn:schemas-upnp-org:metadata-1-0/upnp/" '
                       'xmlns:r="urn:schemas-rinconnetworks-com:metadata-1-0/">'
                       '<item id="1">' + inner + '</item></DIDL-Lite>', quote=True)


class Speaker:
    def __init__(self, track_uri='x-sonos-spotify:spotify%3atrack%3a1?sid=12&amp;flags=8224'):
        self.delay = 0
        self.state = 'PLAYING'
        self.uri = 'x-rincon-queue:RINCON_NP#0'
        self.track_uri = track_uri
        self.duration = '0:03:45'
        self.rel_time = '0:01:12'
        self.media_md = ''
        self.track_md = didl(
            '<dc:title>Tom &amp; Jerry</dc:title>'
            '<dc:creator>Simon &amp; Garfunkel</dc:creator>'
            '<upnp:album>Best &amp; Greatest</upnp:album>'
        )
        self.port = serve(0, self.answer).server_address[1]

    def answer(self, path, headers):
        action = headers['SOAPACTION'].split('#')[1].strip('"')
        if self.delay and action.startswith('Get'):
            time.sleep(self.delay)
        if action == 'GetZoneGroupState':
            return 500, '<s:Envelope><errorCode>501</errorCode></s:Envelope>'
        out = {
            'GetTransportInfo': '<CurrentTransportState>%s</CurrentTransportState>' % self.state,
            'GetVolume': '<CurrentVolume>30</CurrentVolume>',
            'GetMute': '<CurrentMute>0</CurrentMute>',
            'GetMediaInfo': '<CurrentURI>%s</CurrentURI><CurrentURIMetaData>%s</CurrentURIMetaData>' % (
                self.uri, self.media_md),
            'GetPositionInfo': '<TrackURI>%s</TrackURI><TrackDuration>%s</TrackDuration>'
                               '<RelTime>%s</RelTime><TrackMetaData>%s</TrackMetaData>' % (
                                   self.track_uri, self.duration, self.rel_time, self.track_md),
        }.get(action, '')
        return 200, '<s:Envelope><s:Body>%s</s:Body></s:Envelope>' % out


S = Speaker()
S2 = Speaker()
S2.track_md = didl('<dc:title>Second Room</dc:title><dc:creator>Other Artist</dc:creator>')
devices = [{
    'id': '42',
    'name': 'Living Room Sonos',
    'plugin': 'sonos-upnp',
    'stateSource': 'plugin',
    'config': {'host': '127.0.0.1', 'port': S.port},
}]


caps = [['device_state_media']]


def hub(path, headers):
    if path == '/api/status':
        return 200, json.dumps({'capabilities': caps[0]})
    return 200, json.dumps({'devices': devices})


serve(HUB_PORT, hub)
os.makedirs(WORK, exist_ok=True)
hub_sock = os.path.join(WORK, 'hub_np.sock')
if os.path.exists(hub_sock):
    os.unlink(hub_sock)
rx = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
rx.bind(hub_sock)
reports = []
legacy_np = []


def listen():
    while True:
        msg = json.loads(rx.recv(8192))
        now = time.time()
        if 'now_playing' in msg:
            legacy_np.append(msg)
        else:
            reports.append((now, msg))


threading.Thread(target=listen, daemon=True).start()


def dev_state(dev_id='42'):
    for d in reports[-1][1]['states'] if reports else []:
        if d['device'] == dev_id:
            return d
    return {}


def becomes(dev_id='42', timeout=6, **want):
    return wait_for(lambda: bool(dev_state(dev_id)) and all(dev_state(dev_id).get(k, 'missing') == v for k, v in want.items()), timeout)


p = Plugin(BIN, WORK, 'sonos-upnp', {'HARMONY_HUB_SOCKET': hub_sock})
try:
    check('Spotify queue track with double-escaped XML',
          becomes('42', 6, available=True, playing='playing',
                  title='Tom & Jerry', artist='Simon & Garfunkel', album='Best & Greatest',
                  app='Spotify', duration=225))
    check('elapsed is near 72 s (advanced to report time)', 72 <= dev_state('42').get('elapsed', -1) <= 75)
    check('reporter is sonos-upnp', reports[-1][1]['reporter'] == 'sonos-upnp')
    check('no host field or legacy keys in state entry',
          all(k not in dev_state('42') for k in ('host', 'duration_s', 'elapsed_s', 'device_id', 'state')))

    S.state = 'PAUSED_PLAYBACK'
    check('paused keeps metadata', becomes('42', 6, playing='paused', title='Tom & Jerry', artist='Simon & Garfunkel'))

    # Seek jump of 3 s (> 2 s threshold) triggers an early report while playing
    S.state = 'PLAYING'
    S.rel_time = '0:02:30'
    check('seek jump reported',
          wait_for(lambda: dev_state('42').get('playing') == 'playing' and 150 <= dev_state('42').get('elapsed', -1) <= 153, 6))
    t_before_small = len(reports)
    S.rel_time = '0:02:34'  # +4 s while ~1 s passes -> ~3 s jump (> 2 s)
    check('3 s seek jump reported promptly',
          wait_for(lambda: len(reports) > t_before_small and 154 <= dev_state('42').get('elapsed', -1) <= 157, 3))

    S.state = 'TRANSITIONING'
    check('TRANSITIONING stays within playing enum', becomes('42', 6, playing='playing'))

    # Large >12 KB TrackMetaData with 10.5 KB albumArtURI before dc:creator/upnp:album
    long_art = 'http://192.168.1.50:1400/getaa?u=' + ('a' * 10500)
    S.state = 'PLAYING'
    S.track_md = didl(
        '<upnp:albumArtURI>%s</upnp:albumArtURI>'
        '<dc:title>After Long Art</dc:title>'
        '<dc:creator>Creator Intact</dc:creator>'
        '<upnp:album>Album Intact</upnp:album>' % long_art
    )
    check('large >12 KB TrackMetaData parses tags after albumArtURI',
          becomes('42', 6, playing='playing', title='After Long Art',
                  artist='Creator Intact', album='Album Intact'))

    # C0/C1 control char stripping + UTF-8 codepoint boundary truncation (<=127 bytes)
    utf8_long = 'é' * 70  # 140 bytes in UTF-8
    S.track_md = didl(
        '<dc:title>Hi\x07\x85%s</dc:title>'
        '<dc:creator>Bad\tArtist</dc:creator>'
        '<upnp:album>Al\nBum</upnp:album>' % utf8_long
    )
    check('C0/C1 stripped and UTF-8 truncated cleanly to <= 127 bytes',
          wait_for(lambda: dev_state('42').get('artist') == 'Bad Artist'
                   and dev_state('42').get('album') == 'Al Bum'
                   and dev_state('42').get('title', '').startswith('Hi ')
                   and len(dev_state('42')['title'].encode('utf-8')) <= 127
                   and '\x07' not in dev_state('42')['title']
                   and '\x85' not in dev_state('42')['title'], 6))

    # TuneIn radio stream where TrackURI is unrecognized -> preserves app='TuneIn', duration=None, elapsed=None
    S.state = 'PLAYING'
    S.uri = 'x-sonosapi-stream:s12345?sid=254&amp;flags=8224'
    S.track_uri = 'aac://stream.example.org/radio.aac'
    S.duration = 'NOT_IMPLEMENTED'
    S.rel_time = '0:00:05'
    S.media_md = didl('<dc:title>BBC Radio 6 Music</dc:title>')
    S.track_md = didl('<r:streamContent>Radiohead - Karma Police</r:streamContent>')
    check('TuneIn radio splits Artist - Title and sets elapsed/duration null',
          becomes('42', 6, playing='playing', title='Karma Police', artist='Radiohead',
                  album=None, app='TuneIn', duration=None, elapsed=None))

    # Pipe-delimited SiriusXM / Sonos Radio format
    S.track_md = didl('<r:streamContent>TYPE=SNG|TITLE Midnight City|ARTIST M83|ALBUM Hurry Up</r:streamContent>')
    check('pipe-delimited streamContent parses TITLE/ARTIST/ALBUM',
          becomes('42', 6, playing='playing', title='Midnight City', artist='M83', album='Hurry Up', app='TuneIn'))

    # ZPSTR_BUFFERING placeholder falls back to station name from CurrentURIMetaData
    S.track_md = didl('<dc:title>x-sonosapi-stream:raw</dc:title><r:streamContent>ZPSTR_BUFFERING</r:streamContent>')
    check('ZPSTR_BUFFERING and raw URI fall back to station name',
          becomes('42', 6, playing='playing', title='BBC Radio 6 Music', artist=None, album=None, app='TuneIn'))

    # TV input with no metadata: app='TV', title=None (no duplicate title == app)
    S.uri = 'x-sonos-htastream:RINCON_NP:spdif'
    S.track_uri = 'x-sonos-htastream:RINCON_NP:spdif'
    S.media_md = ''
    S.track_md = ''
    check('TV input reports app TV with null title', becomes('42', 6, playing='playing', title=None, app='TV'))

    # Multi-speaker rate limit check
    devices.append({
        'id': '43',
        'name': 'Kitchen Sonos',
        'plugin': 'sonos-upnp',
        'stateSource': 'plugin',
        'config': {'host': '127.0.0.1', 'port': S2.port},
    })
    check('second speaker reported in same state datagram',
          becomes('43', 8, available=True, playing='playing', title='Second Room', artist='Other Artist'))
    check('first speaker still present in same report', dev_state('42').get('app') == 'TV' and dev_state('42').get('title') is None)

    # Stopped clears metadata fields to null and stays quiet outside heartbeat
    S.state = 'STOPPED'
    check('STOPPED sets playing idle and clears media fields',
          becomes('42', 6, playing='idle', title=None, artist=None, album=None, elapsed=None, duration=None))
    stopped_count = len(reports)
    time.sleep(1.5)
    check('stopped does not burst duplicate reports', len(reports) - stopped_count <= 1)

    # Playing again, then speaker goes offline -> clears media fields to null
    S.state = 'PLAYING'
    check('playing again before offline test', becomes('42', 6, playing='playing', app='TV', title=None))
    S.delay = 3.0
    check('offline speaker clears media fields',
          becomes('42', 12, available=False, power='unknown', playing=None,
                  title=None, artist=None, album=None, elapsed=None, duration=None))
    S.delay = 0
    check('speaker back online resumes media metadata', becomes('42', 10, available=True, playing='playing', app='TV', title=None))

    gaps = [b[0] - a[0] for a, b in zip(reports, reports[1:])]
    check('no separate now_playing datagram emitted', not legacy_np)
    check('rate limited <= 1/s across both speakers (min gap %.2f s)' % min(gaps), min(gaps) > 1.1)
finally:
    check('clean stop', p.stop() == 0)

if failures:
    print(open(os.path.join(WORK, 'plugin.log')).read()[-3000:])
sys.exit(1 if failures else 0)
