"""Seed inputs for fuzz.c: Music Assistant messages, the same as WebSocket frames, the Hub's device
list and datagrams. Usage: mkseeds.py <dir>"""
import json, os, struct, sys
out = sys.argv[1]


def w(name, s):
    open(os.path.join(out, name), 'wb').write(s.encode() if isinstance(s, str) else s)


def frame(payload, op=1, fin=True, mask=None, ext=None):
    b = payload.encode() if isinstance(payload, str) else payload
    h = bytes([(0x80 if fin else 0) | op])
    m = 0x80 if mask else 0
    n = len(b)
    if ext == 127 or n > 65535:
        h += bytes([m | 127]) + struct.pack('>Q', n)
    elif ext == 126 or n > 125:
        h += bytes([m | 126]) + struct.pack('>H', n)
    else:
        h += bytes([m | n])
    if mask:
        h += mask
        b = bytes(c ^ mask[i & 3] for i, c in enumerate(b))
    return h + b


# a player with decoys before the real keys, as Music Assistant 2.11 sends one
player = dict(device_info={'name': 'decoy', 'volume_level': 99, 'player_id': 'decoy'},
              source_list=[{'id': 'x', 'playback_state': 'playing', 'available': False}],
              group_members=['volume_level', 'player_id'], player_id='RINCON_A', name='Living Room',
              available=True, powered=None, playback_state='paused', volume_level=30, volume_muted=False,
              group_volume=50, group_volume_muted=None, current_media={'title': 'a "volume_level": 77 \u2019'})
msgs = {
    'hello': {'server_id': 'x', 'server_version': '2.11.1', 'schema_version': 133},
    'auth_ok': {'message_id': '1', 'result': {'authenticated': True, 'user': {'name': 'x'}}, 'partial': False},
    'auth_refused': {'message_id': '1', 'error_code': 23, 'details': 'Invalid or expired token'},
    'auth_busy': {'message_id': '1', 'error_code': 999, 'details': 'starting'},
    'found': {'message_id': '2', 'result': player, 'partial': False},
    'not_found': {'message_id': '3', 'result': None, 'partial': False},
    'lookup_error': {'message_id': '3', 'error_code': 5, 'details': 'no such player'},
    'vol_done': {'message_id': '4', 'result': None},
    'updated': {'event': 'player_updated', 'object_id': 'RINCON_A', 'data': player},
    'added': {'event': 'player_added', 'object_id': 'RINCON_B', 'data': dict(player, player_id='RINCON_B')},
    'removed': {'event': 'player_removed', 'object_id': 'RINCON_A', 'data': None},
    'other_event': {'event': 'queue_updated', 'object_id': 'RINCON_A', 'data': {'items': list(range(50))}},
}
for k, m in msgs.items():
    w('msg_' + k, json.dumps(m))
w('msg_pretty', json.dumps(msgs['updated'], indent='\t'))
upd, found = json.dumps(msgs['updated']), json.dumps(msgs['found'])
w('frames_plain', frame(json.dumps(msgs['hello'])) + frame(json.dumps(msgs['auth_ok'])) + frame(found) + frame(upd))
w('frames_fragmented', frame(upd[:40], fin=False) + frame(b'\0', op=9) + frame(upd[40:], op=0))
w('frames_masked_ext', frame(found, mask=b'\x01\x02\x03\x04', ext=126) + frame('{}', ext=127) + frame(b'', op=10))
w('frames_close', frame(upd) + frame(b'\x03\xe8', op=8) + frame(upd))


def dev(i, player='living room', source='plugin', **cfg):
    d = {'id': i, 'name': 'MA "x" {[', 'plugin': 'music-assistant',
         'config': dict({'host': '127.0.0.1', 'port': 8095, 'token': 'tok', 'player': player}, **cfg),
         'commands': [{'name': 'C%d' % n, 'keyCode': 'PLUGIN:music-assistant:}]"'} for n in range(5)]}
    if source:
        d['stateSource'] = source
    if i == '9':  # its config before its own fields, with keys of the same names
        d = dict({'config': dict({'id': 'wrong', 'plugin': 'wrong', 'stateSource': 'wrong'}, **d.pop('config'))}, **d)
    return d


inv = json.dumps({'a': {'b': [{}]}, 'devices': [dev('8'), dev('9', 'RINCON_A', group_volume=True),
                                                dev('10', source=None), dev('11', host='192.0.2.10')]})
w('inv', 'HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n' + inv)
w('inv_pretty', 'HTTP/1.0 200 OK\r\n\r\n' + json.dumps(json.loads(inv), indent='\t').replace('\n', '\r\n'))
for n, (c, extra) in enumerate([('VolumeUp', {'action': 'press'}), ('VolumeDown', {'action': 'repeat'}),
                                ('SetVolume', {'value': 90}), ('MuteToggle', {}), ('FastForward', {'action': 'press'}),
                                ('Rewind', {'action': 'repeat'}), ('FastForward', {'action': 'release'}),
                                ('PowerOff', {}), ('Play', {}), ('SeekBack', {}), ('pair', {'action': 'start_pair'}),
                                ('Nope', {})]):
    m = {'id': 'r%d' % n, 'plugin_id': 'music-assistant', 'command': c, 'action': 'tap', 'ts': 0,
         'config': {'host': '127.0.0.1', 'port': 8095, 'token': 'tok', 'player': 'Living Room',
                    'max_volume': 50, 'group_volume': n % 2 == 0, 'seek_step': 30}}
    m.update(extra)
    w('dgram%02d' % n, json.dumps(m))
