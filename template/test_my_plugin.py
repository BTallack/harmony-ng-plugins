#!/usr/bin/env python3
"""Host test of the template: a fake device (HTTP on 127.0.0.1:18081) and the Hub's datagrams.
Copy it with the template; scripts/fake_ws.py has the Plugin helper and a fake WebSocket TV.
Built with -DBURST_MS=3000 (scripts/run_host_tests.sh).
Usage: test_my_plugin.py <binary> <work dir>"""
import http.server, json, os, queue, socket, sys, threading, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'scripts'))
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
keys = queue.Queue()


class Device(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        keys.put(self.path)
        self.send_response(200)
        self.send_header('Content-Length', '0')
        self.end_headers()

    do_GET = do_POST

    def log_message(self, *a):
        pass


def key(timeout=1.0):
    try:
        return keys.get(timeout=timeout)
    except queue.Empty:
        return None


def device(port):
    s = http.server.ThreadingHTTPServer(('127.0.0.1', port), Device)
    threading.Thread(target=s.serve_forever, daemon=True).start()


device(18081)
p = Plugin(BIN, WORK, 'my-plugin', {'HARMONY_EVENTS': 'config_changed,command_sent:all'})
cfg = {'host': '127.0.0.1', 'port': 18081}
try:
    p.send('Home', config=cfg)
    check('tap Home -> POST /key/Home', key() == '/key/Home')
    for a in ('press', 'repeat', 'release'):
        p.send('Home', a, config=cfg)
    check('held Home -> once', key() == '/key/Home' and key(0.4) is None)
    for a in ('press', 'repeat', 'repeat', 'release'):
        p.send('VolumeUp', a, config=cfg)
    check('held VolumeUp -> on press and each repeat', [key() for _ in range(3)] == ['/key/VolumeUp'] * 3)
    p.clear_status()
    p.send('pair', 'start_pair', host='127.0.0.1', port=18081)
    st = p.status()
    check('pairing: device found', st and st['ok'] and st['stage'] == 'done')
    key()  # the pairing's GET /

    def event(name, data):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.sendto(json.dumps({'event': name, 'data': data}, separators=(',', ':')).encode(), p.sock)
        s.close()

    p.send('Home', device_id='7', config=cfg)  # the plugin's device is 7
    key()
    sent = {'device': '7', 'command': 'Home', 'transport': 'ir', 'action': 'tap', 'config': cfg}
    event('command_sent', dict(sent))
    check('event: the command in it is not run', key(1.0) is None)
    on = dict(sent, command='PowerOn', power='on')
    event('command_sent', on)
    check('event: switched on by infrared -> the device is asked once, until it answers',
          key(2.0) == '/' and key(1.2) is None)
    event('command_sent', dict(on, device='3', linkedTo=['4', '7']))
    check('event of a linked device: "linkedTo" names ours, not as the first', key(2.0) == '/' and key(1.2) is None)
    event('command_sent', dict(on, device='3', linkedTo=['77', '4']))
    event('command_sent', dict(on, device='3', files=['7']))
    event('command_sent', dict(on, device='3', linkedTo=[], files=['7']))
    event('command_sent', dict(on, device='3', linkedTo=['a","7', 'b\\']))
    check('event of a device linked to others only: nothing', key(1.2) is None)
    event('command_sent', dict(on, device='3', commands={'linkedTo': {'power': 'on'}}, linkedTo=['7']))
    check('a command named "linkedTo" before the list does not hide it', key(2.0) == '/' and key(1.2) is None)
    event('device_state', {'type': 'device_state', 'devices': [{'device': '7', 'power': 'on'}]})
    check('another event with a power starts nothing', key(1.2) is None)
    big = dict(sent, command='PowerOn', pad='', power='on')
    big['pad'] = 'x' * (4095 - len(json.dumps({'event': 'command_sent', 'data': big}, separators=(',', ':'))))
    event('command_sent', big)
    check('an event of 4095 bytes is read to its end', key(2.0) == '/' and key(1.2) is None)
    event('command_sent', on)
    start, asked = time.monotonic(), None
    while time.monotonic() - start < 2 and not asked:  # something else comes all the time
        event('config_changed', {'files': ['settings', 'devices']})
        asked = key(0.1)
    check('the device is asked in time on a busy socket too', asked == '/' and time.monotonic() - start < 1.5)

    p.send('Home', device_id='7', config=dict(cfg, port=18082))  # nobody answers there
    event('command_sent', on)
    time.sleep(4)
    device(18082)
    check('a device that does not answer is asked for BURST_MS at most', key(1.2) is None)
    p.send('Home', device_id='7', config=cfg)
    key()

    event('x' * 40, {'command': 'Home', 'pad': 'x' * 3900})
    event('x' * 40, sent)
    check('an event with a name too long for the plugin is not a command either', key(1.0) is None)
    p.send('Home', device_id='7', config=dict(cfg, note={'event': 'x'}))
    check('a command with "event" further inside is a command', key() == '/key/Home' and key(0.4) is None)
    p.send('Home', device_id='7', device_name='a"}"b', config=dict(cfg, event='x'))
    check('also after a text with quotes and brackets', key() == '/key/Home' and key(0.4) is None)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
check('HARMONY_EVENTS is read', not p.logged('sends no events'))
p = Plugin(BIN, WORK + '_none', 'my-plugin', {'HARMONY_EVENTS': 'command_sent_x,x_command_sent'})
p.stop()
check('an event of a similar name is not the one', p.logged('sends no events'))
print('template: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
