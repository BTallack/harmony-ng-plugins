"""Fake Samsung IP Control (JSON-RPC over HTTPS) for the host tests of the Samsung plugins.

FakeIpc(port, work, on_call=...) answers in threads. on_call(method, params) gives the "result" (a
dict), or raises RpcError(code) for an error of the device. The token is checked here:
.tokens holds the valid ones. Every request is kept in .calls as (time, method, params).
How it behaves (change it at any time):
  allow     'yes': createAccessToken gives a token at once; 'wait': after allow_now(); 'no': refused;
            'off': HTTP 400, as a soundbar with IP control switched off
  gap       so many seconds have to be between two requests for a token, else the connection is closed
  one       True: a new token makes the older ones invalid
  bad_token 'top' (-32700 beside "jsonrpc"), 'code' (-32010) or 'http' (HTTP 400 without a body)
  keep      False: the connection is closed after each answer, as a 2019 TV does
  hang      True: requests get no answer
  length    the Content-Length of the answers, instead of the right one
  drop      so many requests get their connection closed instead of an answer"""
import json, socket, ssl, threading, time
from fake_ws import make_cert


class RpcError(Exception):
    def __init__(self, code):
        self.code = code


class FakeIpc:
    def __init__(self, port, work, on_call=None, host='127.0.0.1', cert='ipc', token='IPC-TOKEN-1'):
        self.port, self.host, self.work, self.on_call = port, host, work, on_call or (lambda m, p: {})
        self.token, self.tokens = token, set()
        self.allow, self.bad_token, self.keep, self.hang, self.drop, self.delay, self.length = 'yes', 'top', False, False, 0, 0, None
        self.gap, self.one, self.asked = 0, False, 0
        self.calls, self.conns, self.together, self.most = [], 0, 0, 0
        self.lock, self.allowed, self.srv, self.open = threading.Lock(), threading.Event(), None, []
        self.start(cert)

    def start(self, cert='ipc'):
        self.stop()
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        self.ctx.set_ciphers('AES256-GCM-SHA384:AES128-GCM-SHA256')   # plain RSA, as the TV
        self.ctx.load_cert_chain(*make_cert(self.work, cert))
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((self.host, self.port))
        self.srv.listen(8)
        threading.Thread(target=self._accept, args=(self.srv,), daemon=True).start()

    def stop(self):
        """Nothing listens: a connection is refused"""
        if self.srv:
            try:
                self.srv.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.srv.close()
        self.srv = None
        self.close_open()

    def close_open(self):
        for s in self.open:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.open = []

    def allow_now(self):
        self.allowed.set()

    def methods(self, since=0):
        return [m for t, m, _ in list(self.calls) if t > since]

    def sets(self, since=0):
        """The calls that set something: (method, parameters)"""
        return [(m, p) for t, m, p in list(self.calls) if t > since and p]

    def _accept(self, srv):
        while True:
            try:
                raw, _ = srv.accept()
            except OSError:
                return
            self.conns += 1
            threading.Thread(target=self._serve, args=(raw,), daemon=True).start()

    def _serve(self, raw):
        try:
            s = self.ctx.wrap_socket(raw, server_side=True)
            self.open.append(s)
            f = s.makefile('rb')
            while self._request(s, f):
                pass
        except (OSError, ssl.SSLError, ValueError):
            pass
        finally:
            try:
                s.unwrap()
            except (NameError, OSError, ValueError):
                pass
            raw.close()

    def _request(self, s, f):
        line = f.readline()
        if not line:
            return False
        head = {}
        while True:
            h = f.readline().strip().decode()
            if not h:
                break
            k, v = h.split(':', 1)
            head[k.lower()] = v.strip()
        q = json.loads(f.read(int(head['content-length'])))
        ok = line == b'POST / HTTP/1.1\r\n' and head.get('content-type') == head.get('accept') == 'application/json'
        params = dict(q.get('params', {}))
        token = params.pop('AccessToken', None)
        with self.lock:
            self.calls.append((time.time(), q['method'] if ok else 'BAD REQUEST', params))
            self.together += 1
            self.most = max(self.most, self.together)
        try:
            return self._answer(s, q, token, params)
        finally:
            with self.lock:
                self.together -= 1

    def _answer(self, s, q, token, params):
        if self.drop:
            self.drop -= 1
            return False
        if self.hang:
            s.settimeout(30)
            s.recv(1)
            return False
        time.sleep(self.delay)
        a, status = {'jsonrpc': '2.0', 'id': q['id']}, '200 OK'
        if q['method'] == 'createAccessToken':
            early, self.asked = time.time() - self.asked < self.gap, time.time()
            if early:
                return False
            if self.allow == 'wait':
                self.allowed.wait(60)
                self.allowed.clear()
            if self.allow == 'off':
                a, status = None, '400 Bad Request'
            elif self.allow == 'no':
                a['error'] = {'code': -32002, 'message': 'Refused'}
            else:
                if self.one:
                    self.tokens.clear()
                    self.token = 'IPC-TOKEN-%d' % len(self.calls)
                self.tokens.add(self.token)
                a['result'] = {'AccessToken': self.token}
        elif token not in self.tokens:
            if self.bad_token == 'http':
                a, status = None, '400 Bad Request'
            elif self.bad_token == 'code':
                a['error'] = {'code': -32010, 'message': 'Unauthorized'}
            else:
                a.update(code=-32700, message='Parse error')
        else:
            try:
                a['result'] = self.on_call(q['method'], params)
            except RpcError as e:
                a['error'] = {'code': e.code, 'message': 'Error'}
        body = json.dumps(a).encode() if a is not None else b''
        s.sendall(('HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\n%s\r\n'
                   % (status, self.length or len(body), '' if self.keep else 'Connection: close\r\n')).encode())
        s.sendall(body)     # the body comes in a TLS record of its own
        return self.keep
