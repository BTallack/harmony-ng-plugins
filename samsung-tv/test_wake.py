#!/usr/bin/env python3
"""samsung-tv: waking a TV that is off the network, against fake_tv.py. Built with -DWAKE_FOR_MS=12000.
Usage: test_wake.py <samsung_tv binary> <work dir>"""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fake_tv import FakeHub, FakeTv, HOST, Remote, wait_for  # noqa: E402
from fake_ws import Plugin, check, failures  # noqa: E402

BIN, WORK = sys.argv[1], sys.argv[2]
hub = FakeHub(WORK)
tv = FakeTv(WORK)
p = Plugin(BIN, WORK, 'samsung-tv', {'HARMONY_HUB_SOCKET': hub.path})
send = Remote(p, hub, mac='AA:BB:CC:00:11:22')


def packets():
    return open(p.log_path).read().count('Wake-on-LAN sent')


try:
    for _ in range(2):
        p.clear_status()
        p.send('pair', 'start_pair', host=HOST, port=8002, timeout_s=20)
        p.status()
    tv.off_network()
    check('PowerOff on a TV off the network: ok, it is off', send('PowerOff') is True)
    check('PowerOn: ok with the first packet (%.1f s)' % send.took, send('PowerOn') is True and send.took < 2 and packets() == 1)
    time.sleep(5.4)
    check('repeated after 5 s', packets() == 2)
    s = time.time()
    send('Connect', timeout=0.1)
    tv.on_network('standby')
    check('the TV answers, but only in standby: switched on', wait_for(lambda: tv.power == 'on', 7))
    n = packets()
    time.sleep(5.5)
    check('and no more packets', packets() == n)
    tv.off_network()
    send('PowerOn')
    n = packets()
    t = time.time()
    check('PowerOff ends it', send('PowerOff') is True)
    time.sleep(6)
    check('no more packets', packets() == n)
    send('PowerOn')
    n = packets()
    check('a TV that never wakes: given up', wait_for(lambda: p.logged('did not wake up'), 14))
    check('after a few packets (%d)' % (packets() - n), packets() - n == 2)
    send.cfg['mac'] = ''
    r = send('PowerOn')
    check('no MAC address known: said', isinstance(r, str) and 'MAC address' in r)
finally:
    rc = p.stop()
check('stops on SIGTERM', rc == 0)
log = open(p.log_path).read()
check('no address in the log', '127.0.0.' not in log and '.test' not in log)
print('samsung-tv wake: %s' % ('all passed' if not failures else '%d FAILED' % len(failures)))
sys.exit(1 if failures else 0)
