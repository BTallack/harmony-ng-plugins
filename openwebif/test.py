"""Run from this directory with python3 test.py <binary or emulator command...>."""
import base64, json, os, queue, socket, subprocess, sys, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

events = queue.Queue()
class Box(BaseHTTPRequestHandler):
    def log_message(self,*args): pass
    def do_GET(self):
        token = self.headers.get("Authorization")
        events.put((self.path,token))
        self.send_response(401 if token == bad else 200)
        self.end_headers()
        self.wfile.write(b'{"result": true}')

def basic(pair):
    return 'Basic '+base64.b64encode(pair.encode()).decode()

bad = basic('test:wrong')
with HTTPServer(('127.0.0.1',0),Box) as server, tempfile.TemporaryDirectory() as d:
    threading.Thread(target=server.serve_forever,daemon=True).start()
    path = d+'/plugin.sock'
    proc = subprocess.Popen(sys.argv[1:]+[path],stderr=subprocess.PIPE,stdin=subprocess.PIPE)
    pipe = os.getenv("TEST_PIPE")
    sock = None if pipe else socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
    def send(cmd,action='tap',**options):
        config = dict(ip_address='127.0.0.1',port=server.server_port)
        config.update(options)
        msg = dict(plugin_id='openwebif',device_id='1',command=cmd,action=action,config=config)
        data=json.dumps(msg,ensure_ascii=False).encode()
        if pipe:
            proc.stdin.write(data+b"\n")
            proc.stdin.flush()
        else: sock.sendto(data,path)
    try:
        for i in range(200):
            if pipe or os.path.exists(path): break
            if proc.poll() is not None: raise RuntimeError(proc.stderr.read())
            time.sleep(.01)
        commands = json.loads(Path(__file__).with_name("manifest.json").read_text())['device_definition']['default_commands']
        for cmd in commands:
            send(cmd['keyCode'].split(':')[-1])
            url,auth = events.get(timeout=2)
            assert url.startswith('/api/') and auth is None
        send('PowerOff','release')
        send('PowerToggle','repeat')
        send('Unknown')
        send('Select',port=65536)
        send('Select',username='test')
        send('PowerOn','press')
        assert events.get(timeout=2)==('/api/powerstate?newstate=4',None)
        send('PowerOff')
        assert events.get(timeout=2)==('/api/powerstate?newstate=5',None)
        send('DirectionUp','repeat')
        assert events.get(timeout=2)==('/api/remotecontrol?command=103',None)
        send('Info',username='test',password='wrong')
        assert events.get(timeout=2)[1]==bad
        secret='abc:"&+%ü!'+chr(92)
        send('Select',username='test',password=secret,port=str(server.server_port))
        assert events.get(timeout=2)==('/api/remotecontrol?command=352',basic('test:'+secret))
        send('Exit')
        assert events.get(timeout=2)==('/api/remotecontrol?command=174',None)
        time.sleep(.05)
        assert events.empty()
    finally:
        proc.terminate()
        log=proc.communicate(timeout=3)[1]
        if sock: sock.close()
        server.shutdown()
    assert b'Access denied' in log and b'wrong' not in log and b'abc' not in log, log
    print(len(commands),'commands, lifecycle, validation and Basic auth OK')
