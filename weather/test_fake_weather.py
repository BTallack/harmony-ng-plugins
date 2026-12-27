#!/usr/bin/env python3
"""weather against a fake Open-Meteo (towns and forecast), a fake Hub (its device list and its report
socket) and a stand-in for hub_fetch. In parts that can run at the same time (run_tests.sh builds and
runs them all): numbers, trouble, places. Usage: test_fake_weather.py <bin> <work> <part> <hub port>"""
import atexit, http.server, json, os, re, signal, socket, sys, threading, time, urllib.parse
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
sys.stdout.reconfigure(line_buffering=True)
from fake_ws import Plugin, check, failures, wait_for  # noqa: E402
BIN, WORK, PART, HUB_PORT = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
METEO_PORT = HUB_PORT + 1
os.makedirs(WORK, exist_ok=True)


def forecast(**over):
    f = {'latitude': 41.9, 'longitude': -87.6, 'generationtime_ms': 0.2, 'utc_offset_seconds': -21600, 'timezone': 'X/Y', 'elevation': 3.0,
         'current_units': {'time': 'iso8601', 'temperature_2m': '°F', 'weather_code': 'wmo code'},
         'current': {'time': '2026-12-27T09:30', 'interval': 900, 'temperature_2m': 63.5, 'apparent_temperature': 62.4, 'weather_code': 2, 'is_day': 1,
                     'relative_humidity_2m': 58, 'wind_speed_10m': 7.6},
         'hourly_units': {'time': 'iso8601', 'temperature_2m': '°F'},
         'hourly': {'time': ['2026-12-27T%02d:00' % h for h in range(9, 16)], 'temperature_2m': [64.0, 65.4, 67, 69, 70, 68, -0.4],
                    'weather_code': [2, 2, 2, 3, 51, 63, 95], 'is_day': [1, 1, 1, 1, 1, 1, 0], 'precipitation_probability': [10, 11, 12, 20, 40, 70, 80]},
         'daily_units': {'time': 'iso8601'},
         'daily': {'time': ['2026-12-%d' % d for d in range(27, 33)], 'weather_code': [2, 95, 63, 3, 0, 2], 'temperature_2m_max': [71, 70.6, 66, 62, 64, 68],
                   'temperature_2m_min': [52, 58, 51, 44, 41, 47], 'precipitation_probability_max': [10, 80, None, 20, 0, 10],
                   'sunrise': ['2026-12-%dT06:44' % d for d in range(27, 33)], 'sunset': ['2026-12-%dT16:56' % d for d in range(27, 33)]}}
    for k, v in over.items():
        a, b = k.split('__')
        f[a][b] = v
    return f


class Meteo:
    calls, fail, answer, slow = [], False, forecast(), 0
    towns = [
        {'id': 1, 'name': 'Springfield', 'latitude': 39.80172, 'longitude': -89.64371, 'country_code': 'US', 'admin1_id': 5, 'postcodes': ['%05d' % i for i in range(300)],
         'country': 'United States', 'admin1': 'Illinois', 'admin2': 'Sangamon'},
        {'id': 2, 'name': 'Springfield', 'latitude': 37.21533, 'longitude': -93.29824, 'country_code': 'US', 'country': 'United States', 'admin1': 'Missouri'},
        {'id': 3, 'name': 'Springfïeld', 'latitude': -37.5, 'longitude': 144.1, 'country_code': 'AU', 'country': 'Australia', 'admin1': 'Victoria'}]


class MeteoApi(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        Meteo.calls.append(self.path)
        time.sleep(Meteo.slow)
        if Meteo.fail:
            self.send_error(503)
            return
        q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
        if self.path.startswith('/v1/search'):
            n = q['name'][0]
            body = {'results': Meteo.towns} if n == 'Springfield' else {'generationtime_ms': 0.1}
        else:
            body = Meteo.answer
        body = body if isinstance(body, bytes) else json.dumps(body, ensure_ascii=False, separators=(',', ':')).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


class HubApi(MeteoApi):
    devices = []

    def do_GET(self):
        body = json.dumps({'devices': [{'id': '7', 'name': 'TV', 'plugin': 'wiim', 'config': {'place': 'Rome'}, 'commands': []}] + HubApi.devices}, indent=1).encode()
        self.send_response(200)
        self.end_headers()
        self.wfile.write(body)


def dev(place, i='21', **cfg):
    return {'id': i, 'name': 'Weather', 'plugin': 'weather', 'stateSource': 'plugin', 'config': dict(cfg, place=place), 'commands': [{'name': 'Refresh'}]}


for port, h in ((HUB_PORT, HubApi), (METEO_PORT, MeteoApi)):
    threading.Thread(target=http.server.ThreadingHTTPServer(('127.0.0.1', port), h).serve_forever, daemon=True).start()
hub_path = os.path.join(WORK, 'hub.sock')
if os.path.exists(hub_path):
    os.unlink(hub_path)
hub = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
hub.bind(hub_path)
reports = []


def listen():
    while True:
        m = json.loads(hub.recv(8192))
        m['_at'] = time.time()
        reports.append(m)


threading.Thread(target=listen, daemon=True).start()
states = lambda: [r for r in reports if 'states' in r]
last = lambda i='21': next((d for d in (states()[-1]['states'] if states() else []) if d['device'] == i), None)
forecasts = lambda: [c for c in Meteo.calls if c.startswith('/v1/forecast')]


def place(*devices):
    """Sets the Hub's devices and waits until the plugin read them (twice, so that a read under way does not count)"""
    HubApi.devices = list(devices)
    time.sleep(1.6)


os.makedirs('/tmp/plugins', exist_ok=True)
url = 'http://127.0.0.1:%d' % METEO_PORT
env = {'HARMONY_HUB_SOCKET': hub_path, 'WEATHER_API': url, 'WEATHER_TOWNS': url, 'WEATHER_TMP': WORK, 'HUB_FETCH': os.path.join(HERE, 'fake_fetch.sh')}
HubApi.devices = [dev('41.87811,-87.62980', label='Home')]
p = Plugin(BIN, WORK, 'weather', env)
atexit.register(lambda: p.proc.poll() is None and p.proc.kill())  # also when a check raises or time runs out
signal.signal(signal.SIGTERM, lambda *a: sys.exit(1))
s = wait_for(lambda: last() and last()['available'] and last(), 6)
check('the weather is reported', bool(s))
s = s or {}
if PART == 'numbers':
    now = int(time.time() // 60)
    check('the name from the settings goes to the remote', s.get('app') == 'Home')
    check('the temperature is rounded, with its words', s.get('title') == '64°F Partly Cloudy')
    m = re.match(r'w1 (\d+) (.*)$', s.get('artist') or '')
    check('now and the next 6 hours, the running hour left out', bool(m) and abs(int(m.group(1)) - now) <= 1 and
          m.group(2) == '-360 2 64 62|10 2,65,11 2,67,12 3,69,20 51,70,40 63,68,70 195,0,80 0')
    check('today and the next 5 days, a missing chance of rain is 0', s.get('album') == '8 58 10 F 404 1016|2,71,52,10 95,71,58,80 63,66,51,0 3,62,44,20 0,64,41,0 2,68,47,10')
    check('the position sent is rounded to two decimals', 'latitude=41.88&longitude=-87.63&' in forecasts()[0])
    check('Fahrenheit and mph are asked for', 'temperature_unit=fahrenheit&wind_speed_unit=mph' in forecasts()[0])
    check('coordinates need no town search', not any('/v1/search' in c for c in Meteo.calls))

    n = len(forecasts())
    check('it is fetched again after its time', bool(wait_for(lambda: len(forecasts()) > n, 4)))
    gaps = [b['_at'] - a['_at'] for a, b in zip(states(), states()[1:])]
    check('reports are at least a second apart', all(g > .95 for g in gaps))

    Meteo.answer = forecast(current__temperature_2m=104.4, current__apparent_temperature=-112.6, current__weather_code=99, current__is_day=0, current__relative_humidity_2m=100,
                            current__wind_speed_10m=212.4, hourly__temperature_2m=[-100.2] * 7, hourly__weather_code=[99] * 7, hourly__is_day=[0] * 7,
                            hourly__precipitation_probability=[100] * 7, hourly__time=['2026-12-27T%02d:00' % h for h in range(16, 23)], daily__weather_code=[99] * 6,
                            daily__temperature_2m_max=[-99.4] * 6, daily__temperature_2m_min=[-99.4] * 6, daily__precipitation_probability_max=[100] * 6)
    s = wait_for(lambda: last() and last()['title'].startswith('104') and last(), 5) or {}
    check('the longest texts fit the Hub (127 bytes)', all(0 < len((s.get(k) or '').encode()) <= 127 for k in ('title', 'artist', 'album')) and (s.get('album') or '').endswith(' 99,-99,-99,100'))
    check('night is 100 more', ' 199 104 -99|17 199,-99,100 ' in (s.get('artist') or ''))
elif PART == 'trouble':
    good = s.get('artist')
    broken = forecast()
    del broken['daily']['sunset']
    for k, (name, bad) in enumerate((('without sunset', broken), ('with a null temperature', forecast(current__temperature_2m=None)), ('with 5 days', forecast(daily__temperature_2m_max=[1] * 5)),
                      ('that is no JSON', b'<html>busy</html>'), ('cut in the middle', json.dumps(forecast()).encode()[:700]), ('that is empty', b''))):
        Meteo.answer = bad
        n = len(forecasts())
        wait_for(lambda: len(forecasts()) > n + 1, 8)
        check('an answer %s changes nothing' % name, not last() or not last()['available'] or last()['artist'] == good)
        Meteo.answer = forecast(current__temperature_2m=50 + k)
        s = wait_for(lambda: last() and last()['available'] and last()['title'].startswith('%d' % (50 + k)) and last(), 8) or {}
        check('the weather is back after an answer ' + name, bool(s))
        good = s.get('artist')

    Meteo.fail = True
    n = len(forecasts())
    wait_for(lambda: len(forecasts()) > n, 5)
    check('a failed fetch keeps the last weather', last()['available'] and last()['artist'].split(' ', 2)[2] == good.split(' ', 2)[2])
    check('old weather is given up in the end', bool(wait_for(lambda: last()['available'] is False, 8)))
    n, k = len(forecasts()), len(states())
    time.sleep(5)
    check('reports go on without news (the Hub forgets after 90 s)', len(states()) - k >= 2)
    check('a server in trouble is asked ever less often', len(forecasts()) - n <= 3)
    Meteo.fail = False
elif PART == 'places':
    HubApi.devices = [dev('Springfield, Missouri')]
    s = wait_for(lambda: last() and last()['available'] and last()['app'] == 'Springfield' and last(), 6) or {}
    check('a town in the named state is found', 'latitude=37.22&longitude=-93.30' in forecasts()[-1] and s.get('app') == 'Springfield')
    for where, lat in (('Springfield', '39.80'), ('Springfield, mo', '37.22'), ('Springfield,Australia', '-37.50'), ('Springfield, AU', '-37.50'), ('Springfield, IL', '39.80')):
        n = len(forecasts())
        place(dev(where))
        wait_for(lambda: len(forecasts()) > n, 4)
        check('%r is at %s' % (where, lat), 'latitude=%s&' % lat in forecasts()[-1])
    place(dev('Springfield, Texas'))
    n = len(forecasts())
    time.sleep(1)
    check('a town that is not there gets no other weather', len(forecasts()) == n and last()['available'] is False)
    check('the log says why', p.logged('no such town for device 21'))
    place(dev('São Paulo & co=1'))
    check('odd letters are escaped in the search', any('name=S%C3%A3o%20Paulo%20%26%20co%3D1&count' in c for c in Meteo.calls))

    n = len(forecasts())
    place(dev('10,20', celsius=True, label='Zwölf Boxkämpfer jagen Viktor quer'), dev('-10 , -20.5', '22'))
    wait_for(lambda: last('22') and last('22')['available'] and last('21')['available'], 6)
    check('Celsius and km/h are the API\'s own units', any('latitude=10.00' in c and 'unit' not in c for c in forecasts()[n:]) and '°C ' in last()['title'] and ' C ' in last()['album'])
    check('a second place has its own weather', any('latitude=-10.00&longitude=-20.50' in c for c in forecasts()[n:]) and '°F ' in last('22')['title'])
    check('a long name is cut to 31 bytes between letters', last()['app'] == 'Zwölf Boxkämpfer jagen Viktor' or last()['app'].encode() == 'Zwölf Boxkämpfer jagen Viktor quer'.encode()[:31])

    place(dev('10,20', celsius=True))
    check('a removed device is not reported any more', bool(wait_for(lambda: last('22') is None and last() is not None, 1.2)))

    Meteo.slow = 1
    place(dev('11,21'))
    place(dev('12,22'))
    Meteo.slow = 0
    s = wait_for(lambda: 'latitude=12.00' in forecasts()[-1] and last()['available'] and last(), 6)
    check('moving to another place fetches there', bool(s))

    answer = lambda i: wait_for(lambda: next((r for r in reports if r.get('id') == i), None), 3) or {}
    time.sleep(.7)
    n = len(forecasts())
    p.send('Refresh', device_id='21', id='a1')
    check('Refresh is answered', answer('a1').get('ok') is True)
    check('Refresh fetches at once', bool(wait_for(lambda: len(forecasts()) == n + 1, 2)))
    old = last()['artist']
    time.sleep(.3)
    p.send('Refresh', device_id='21', id='a2')
    check('a second Refresh right after it is answered but fetches nothing', answer('a2').get('ok') is True and (time.sleep(.5), len(forecasts()))[1] == n + 1)
    check('but the weather is reported again, changed: the Hub sends events for changes only',
          bool(wait_for(lambda: last()['artist'] != old and last()['artist'].rsplit(' ', 1)[0].split(' ', 2)[2] == old.rsplit(' ', 1)[0].split(' ', 2)[2], 3)))
    place(dev('12,22'), dev('13,23', i='22'))
    check('a second place is reported too', bool(wait_for(lambda: last('22') and last('22')['available'], 6)))
    time.sleep(.7)
    count = lambda i: (last(i).get('artist') or '').split(' ')[-1]  # '' while there is no weather
    p.send('Refresh', device_id='21', id='a4')  # both are fetched again, so neither gets too old below
    two = count('22')
    p.send('Refresh', device_id='22', id='a5')
    wait_for(lambda: count('22') not in ('', two), 5)  # a report can take 2.1 s: 1.1 s between two, 1 s of poll()
    one, two = count('21'), count('22')
    p.send('Refresh', device_id='21', id='a6')
    check('Refresh of one place changes its report', bool(one and wait_for(lambda: count('21') not in ('', one), 5)))
    check('and not that of the other', bool(two) and count('22') in ('', two))
    p.send('Refresh', device_id='99', id='a3')
    check('Refresh of a device that is not there is refused', answer('a3').get('ok') is False)
    check('an unknown command does no harm', (p.send('Nonsense', device_id='21'), time.sleep(.2), p.proc.poll())[2] is None)
else:
    sys.exit('no such part')

place()
n = len(states())
time.sleep(2.5)
check('without a device nothing is sent', len(states()) == n)
check('it stops at once', p.stop() == 0)
check('no answer file is left behind', not os.path.exists(os.path.join(WORK, 'weather-answer.json')))
print('%d failed' % len(failures) if failures else 'ALL PASSED')
sys.exit(1 if failures else 0)
