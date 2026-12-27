"""Fake UPnP media renderer (RenderingControl:1, volume and mute) for the host tests of the Samsung
plugins. FakeUpnp(dev, port, search_port): dev has .volume (int) and .mute (bool). .calls holds (time,
action, value). The description is at /dmr; with search_port the device also answers a search (SSDP).
  fail     True: every action is refused (HTTP 500)
  control  the address of the service, as the description gives it"""
import http.server, re, socket, threading, time

RC = 'urn:schemas-upnp-org:service:RenderingControl:1'


class FakeUpnp:
    def __init__(self, dev, port=9197, search_port=0, path='/dmr', host='127.0.0.1', name='HW-FAKE'):
        self.dev, self.port, self.path, self.host, self.name = dev, port, path, host, name
        self.fail, self.control, self.calls, self.srv, self.searches = False, '/upnp/control/RenderingControl1', [], None, 0
        self.start()
        if search_port:
            self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.udp.bind((host, search_port))
            self.others = []    # more answers to a search: other devices
            threading.Thread(target=self._search, daemon=True).start()

    def actions(self, since=0):
        return [(a, v) for t, a, v in list(self.calls) if t > since]

    def start(self):
        fake = self

        class H(http.server.BaseHTTPRequestHandler):
            def answer(self, code, body):
                body = body.encode()
                self.send_response(code)
                self.send_header('Content-Type', 'text/xml; charset="utf-8"')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                if self.path != fake.path:
                    return self.answer(404, '')
                services = ''.join('<service><serviceType>%s</serviceType><serviceId>x</serviceId><controlURL>%s</controlURL>'
                                   '<eventSubURL>/e</eventSubURL></service>\n' % s for s in (
                                       ('urn:schemas-upnp-org:service:ConnectionManager:1', '/wrong'), (RC, fake.control),
                                       ('urn:schemas-upnp-org:service:AVTransport:1', '/wrong')))
                self.answer(200, '<?xml version="1.0"?>\n<root xmlns="urn:schemas-upnp-org:device-1-0"><device><friendlyName>Fake</friendlyName>'
                            '<modelName>%s</modelName>\n<serviceList>%s</serviceList></device></root>' % (fake.name, services))

            def do_POST(self):
                body = self.rfile.read(int(self.headers['Content-Length'])).decode()
                action = self.headers['SOAPACTION'].strip('"').split('#')
                value = re.search(r'<Desired\w+>(\d+)<', body)
                value = int(value[1]) if value else None
                right = fake.control.endswith(self.path) and action[0] == RC and '<InstanceID>0<' in body and '<Channel>Master<' in body
                fake.calls.append((time.time(), action[1] if right else 'WRONG', value))
                if fake.fail or not right:
                    return self.answer(500, '<s:Envelope><s:Body><s:Fault/></s:Body></s:Envelope>')
                out = ''
                if action[1] == 'GetVolume':
                    out = '<CurrentVolume>%d</CurrentVolume>' % fake.dev.volume
                elif action[1] == 'GetMute':
                    out = '<CurrentMute>%d</CurrentMute>' % fake.dev.mute
                elif action[1] == 'SetVolume':
                    fake.dev.volume = value
                elif action[1] == 'SetMute':
                    fake.dev.mute = bool(value)
                self.answer(200, '<?xml version="1.0" encoding="utf-8"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
                            '<u:%sResponse xmlns:u="%s">%s</u:%sResponse></s:Body></s:Envelope>' % (action[1], RC, out, action[1]))

            def log_message(self, *a):
                pass
        self.srv = http.server.ThreadingHTTPServer((self.host, self.port), H)
        threading.Thread(target=self.srv.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()

    def stop(self):
        if self.srv:
            self.srv.shutdown()
            self.srv.server_close()
        self.srv = None

    def _search(self):
        while True:
            q, src = self.udp.recvfrom(2048)
            self.searches += 1
            answers = list(self.others) + ([(self.host, self.port, self.path)] if self.srv else [])
            for host, port, path in answers:
                s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                s.bind((host, 0))
                # the address in the text is not to be believed
                s.sendto(('HTTP/1.1 200 OK\r\nST: urn:schemas-upnp-org:device:MediaRenderer:1\r\nLocation: http://10.9.9.9:%d%s\r\n\r\n'
                          % (port, path)).encode(), src)
                s.close()
