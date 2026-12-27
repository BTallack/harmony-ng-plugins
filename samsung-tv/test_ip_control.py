#!/usr/bin/env python3
"""samsung-tv and IP Control (samsung_ipc.h) against a fake TV: remote control on 127.0.0.1:8002,
information on 8001, IP Control on 1516 or 1515, and the Hub's device list on 18089.
Usage: test_ip_control.py <samsung_tv binary> <work dir>"""
import http.server, json, os, stat, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import FakeWsServer, Plugin, check, failures, wait_for  # noqa: E402
from fake_ipc import FakeIpc  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
HOST = '127.0.0.1'


class TV:
    """The remote control. allow: False asks the user, True takes everybody"""
    allow, model, pending, keys, paths = False, 'QE65Q90RATXZT', [], [], []


def on_open(c):
    TV.paths.append(c.path)
    if 'token=REMOTE' in c.path:
        c.send({'event': 'ms.channel.connect', 'data': {'clients': []}})
    elif TV.allow:
        c.send({'event': 'ms.channel.connect', 'data': {'clients': [], 'token': 'REMOTE'}})
    else:
        TV.pending.append(c)


def allow_remote():
    wait_for(lambda: TV.pending)
    TV.pending.pop().send({'event': 'ms.channel.connect', 'data': {'clients': [], 'token': 'REMOTE'}})


def json_server(port, answer):
    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            body = json.dumps(answer()).encode()
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *a):
            pass
    threading.Thread(target=http.server.ThreadingHTTPServer((HOST, port), H).serve_forever, daemon=True).start()


devices = []
json_server(18089, lambda: {'devices': devices})
json_server(8001, lambda: {'device': {'modelName': TV.model, 'PowerState': 'on'}})
srv = FakeWsServer(8002, WORK, tls=True, on_open=on_open, on_text=lambda c, t: TV.keys.append((time.time(), json.loads(t))))
ipc = FakeIpc(1515, WORK)
p = Plugin(BIN, WORK, 'samsung-tv')
data = lambda name: os.path.join(p.data, name)


def read(name):
    try:
        return open(data(name)).read().strip()
    except OSError:
        return None


def forget(*names):
    for n in names:
        if os.path.exists(data(n)):
            os.unlink(data(n))


def press(timeout_s=20):
    """The user presses Pair with TV"""
    p.clear_status()
    p.send('pair', 'start_pair', host=HOST, port=8002, timeout_s=timeout_s)
    return time.time()


def said(st, ok, *words):
    return bool(st) and st['ok'] == ok and st['stage'] == ('done' if ok else 'error') and all(w in st['message'] for w in words)


def asked(since):
    return ipc.methods(since).count('createAccessToken')


try:
    # a new TV: two questions, two presses
    t = press()
    check('press 1: the TV asks for the remote control', wait_for(lambda: TV.pending) and p.status(0.3) is None)
    check('and IP Control is not touched meanwhile', ipc.calls == [])
    allow_remote()
    st = p.status()
    check('press 1: remote paired, and the user is told to press again', said(st, True, 'Remote paired', 'press Pair with TV again', 'refuse twice'))
    check('IP Control was found on 1515 without a question', ipc.methods() == ['getTVStates'] and asked(t) == 0)
    check('no IP Control token yet', read('ipc-token-' + HOST) is None)

    ipc.allow = 'wait'
    t = press()
    check('press 2: the TV asks for IP Control, once', wait_for(lambda: asked(t) == 1) and p.status(0.5) is None)
    # a key while the TV shows its question
    n = len(TV.keys)
    s = time.time()
    p.send('Home', config={'host': HOST, 'port': 8002})
    check('a key goes out at once meanwhile', wait_for(lambda: len(TV.keys) > n, 1) and TV.keys[-1][0] - s < 0.2)
    n = len(TV.keys)
    s = time.time()
    p.send('HDMI 2', config={'host': HOST, 'port': 8002})
    check('HDMI 2 as well, as a remote key', wait_for(lambda: len(TV.keys) > n, 1) and TV.keys[-1][1]['params']['DataOfCmd'] == 'KEY_HDMI2' and TV.keys[-1][0] - s < 0.2)
    ipc.allow_now()
    st = p.status()
    check('press 2: paired', said(st, True, 'Paired: remote control and IP Control'))
    check('the token is saved, for the plugin only', read('ipc-token-' + HOST) == 'IPC-TOKEN-1'
          and stat.S_IMODE(os.stat(data('ipc-token-' + HOST)).st_mode) == 0o600)
    check('and the key of the TV pinned, for this port', len(read('ipc-%s-1515.pin' % HOST) or '') == 64)
    log = open(p.log_path).read()
    check('no token in the log', 'IPC-TOKEN' not in log and 'REMOTE' not in log)

    ipc.allow = 'yes'
    before = os.stat(data('ipc-token-' + HOST)).st_mtime_ns
    t = press()
    check('press 3: all works, nothing asked, nothing written', said(p.status(), True, 'Paired: remote control and IP Control', 'Ready') and asked(t) == 0
          and os.stat(data('ipc-token-' + HOST)).st_mtime_ns == before)

    # an update from 1.3.0: the remote control is paired, so the first press asks for IP Control
    forget('ipc-token-' + HOST, 'ipc-%s-1515.pin' % HOST)
    t = press()
    check('a TV paired by 1.3.0: one press pairs IP Control', said(p.status(), True, 'remote control and IP Control') and asked(t) == 1)
    check('its old files stay', read('token-' + HOST) == 'REMOTE' and len(read('tv-%s.pin' % HOST)) == 64)

    # the three ways to reject a token: a new one only because the user pressed
    for how in ('top', 'code', 'http'):
        ipc.tokens.clear()
        ipc.bad_token, ipc.token = how, 'IPC-TOKEN-' + how
        t = press()
        check('token rejected (%s): this press gets a new one' % how, said(p.status(), True, 'Paired') and asked(t) == 1
              and read('ipc-token-' + HOST) == 'IPC-TOKEN-' + how)

    # refused, no answer, connection closed: never a second question
    ipc.tokens.clear()
    ipc.allow = 'no'
    t = press()
    check('IP Control refused: said, with the warning', said(p.status(), False, 'IP Control is not', 'refuse twice'))
    time.sleep(1.5)
    check('and not asked again', asked(t) == 1)
    ipc.allow = 'wait'
    t = press(6)
    st = p.status(8)
    check('nobody answers the question: said in time', said(st, False, 'nobody answered') and 3 < time.time() - t < 6 and asked(t) == 1)
    ipc.allowed.set()
    time.sleep(0.3)
    ipc.allowed.clear()
    ipc.allow, ipc.tokens = 'yes', set()

    old = ipc._answer
    ipc._answer = lambda s, q, token, params: False if q['method'] == 'createAccessToken' else old(s, q, token, params)
    t = press()
    check('the TV closes the connection instead: an error', said(p.status(), False, 'IP Control is not'))
    time.sleep(1)
    check('and one question only', asked(t) == 1)
    ipc._answer = old

    # a TV that keeps the connection open: another request on it
    ipc.keep = True
    n, t = ipc.conns, press()
    check('a TV that keeps connections open: paired', said(p.status(), True, 'Paired'))
    check('over one connection, and one more after the rejected token (%d for %d requests)' % (ipc.conns - n, len(ipc.methods(t))), ipc.conns - n <= 2 and len(ipc.methods(t)) > 8)
    ipc.keep = False

    # another certificate: refused on its own, trusted when the user pairs
    pin, tvpin = read('ipc-%s-1515.pin' % HOST), read('tv-%s.pin' % HOST)
    ipc.start('ipc2')
    sent, old = [], ipc._answer
    ipc._answer = lambda s, q, token, params: sent.append((q['method'], token)) or old(s, q, token, params)
    was, t = read('ipc-token-' + HOST), press()
    check('a new certificate: pairing trusts it', said(p.status(), True) and read('ipc-%s-1515.pin' % HOST) not in (pin, None))
    ipc._answer = old
    check('and pairs it like another TV: the old token does not go there', asked(t) == 1 and sent[0] == ('getTVStates', '0') and sent[1][0] == 'createAccessToken')
    with open(data('tv-%s.pin' % HOST), 'w') as f:
        f.write('0' * 64)
    for c in srv.open_conns():
        c.close()
    time.sleep(0.2)
    n = len(TV.keys)
    p.send('Home', config={'host': HOST, 'port': 8002})
    time.sleep(1)
    check('the remote connection with another certificate: a key is refused', len(TV.keys) == n and p.logged('another key'))
    n = len(TV.paths)
    press()
    check('pairing asks the TV again, without the old token', wait_for(lambda: TV.pending) and 'token=' not in TV.paths[n])
    allow_remote()
    check('and trusts it too', said(p.status(), True) and read('tv-%s.pin' % HOST) == tvpin)

    # 1516: tried first, also when something else listens there
    new = FakeIpc(1516, WORK, token='NEW')
    forget('ipc-token-' + HOST)
    t = press()
    check('IP Control on 1516: used, 1515 not asked', said(p.status(), True, 'Paired') and read('ipc-token-' + HOST) == 'NEW' and ipc.methods(t) == [])
    new._answer = lambda s, q, token, params: s.sendall(b'HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\nConnection: close\r\n\r\nno') and False
    ipc.token = 'IPC-TOKEN-5'
    forget('ipc-token-' + HOST)
    press()
    check('something else on 1516: 1515 is used', said(p.status(), True, 'Paired') and read('ipc-token-' + HOST) == 'IPC-TOKEN-5')
    new.hang = True
    del new._answer
    t = press()
    check('1516 does not answer: 1515 after 2 s', said(p.status(), True, 'Paired: remote control and IP Control', 'Ready') and time.time() - t < 7)
    new.stop()

    # the device's settings
    dev = lambda **c: {'id': '1', 'plugin': 'samsung-tv', 'stateSource': 'assumed', 'commands': [], 'config': dict({'host': HOST, 'port': 8002}, **c)}
    devices[:] = [dev(ip_control=False)]
    t = press()
    check('IP Control off on the device: not looked for', said(p.status(), True, 'Paired: the TV allowed the Hub') and ipc.methods(t) == [])
    devices[:] = [dev(ip_control=True, ip_control_port=1516)]
    t = press()
    check('a port on the device: only that one', said(p.status(), True, 'turn on IP Remote') and ipc.methods(t) == [])
    devices[:] = [dev(ip_control=True, ip_control_port='')]
    check('an empty port: both', press() and said(p.status(), True, 'Paired: remote control and IP Control', 'Ready'))
    devices[:] = [dev()]
    check('a device saved by 1.3.0, without the settings: IP Control on', press() and said(p.status(), True, 'Paired: remote control and IP Control', 'Ready'))
    ipc.length = 2 ** 64 - 1
    check('an answer that names a huge length: read as it is', press() and said(p.status(), True, 'Paired: remote control and IP Control', 'Ready'))
    ipc.length = None

    # no IP Control
    ipc.stop()
    press()
    check('no IP Control: where to turn it on', said(p.status(), True, 'Remote paired', 'IP Remote', 'Expert Settings'))
    check('the token stays', read('ipc-token-' + HOST) == 'IPC-TOKEN-5')
    n = len(TV.keys)
    p.send('Back', config={'host': HOST, 'port': 8002})
    check('keys work as before', wait_for(lambda: len(TV.keys) > n))

    TV.model = 'HW-Q990D'
    press()
    check('a soundbar: the other plugin is named', said(p.status(), False, 'Samsung Soundbar'))
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)
print('samsung-tv IP Control: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
