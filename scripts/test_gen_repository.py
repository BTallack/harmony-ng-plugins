#!/usr/bin/env python3
"""gen_repository.py keeps the release every Hub runs at the top level and the releases that need
a newer Harmony-NG in "next": run from run_host_tests.sh."""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_repository as gr  # noqa: E402

v3 = {'id': 'p', 'name': 'P', 'version': '1.2.0', 'download_url': 'u120', 'sha256': 'a' * 64, 'device_definition': {}}
v4 = {'id': 'p', 'name': 'P', 'version': '1.3.0', 'min_harmony_version': '4.0.0', 'download_url': 'u130',
      'sha256': 'b' * 64, 'device_definition': {}}
rel4 = gr.release_of(v4)

# the minimum rises: the previous release stays at the top level, the new one goes into next
e = gr.place_release(dict(v4), v3)
assert gr.release_of(e) == gr.release_of(v3) and e['next'] == [rel4], e
assert list(e)[-1] == 'device_definition' and e['name'] == 'P', list(e)
# regenerated unchanged, and a later release with the same minimum replaces its block
assert gr.place_release(dict(v4), e) == e
e2 = gr.place_release(dict(v4, version='1.4.0', download_url='u140'), e)
assert gr.release_of(e2) == gr.release_of(v3) and [n['version'] for n in e2['next']] == ['1.4.0'], e2
# the minimum rises again: the block of the previous minimum stays
e5 = gr.place_release(dict(v4, version='2.0.0', min_harmony_version='5.0.0'), e2)
assert [n['version'] for n in e5['next']] == ['1.4.0', '2.0.0'] and e5['version'] == '1.2.0', e5
# no minimum, or the same minimum as the top level: a plain entry
assert 'next' not in gr.place_release(dict(v3, version='1.2.1'), v3)
assert 'next' not in gr.place_release(dict(v4, version='1.3.1'), v4)
assert 'next' not in gr.place_release(dict(v4), None)

# v4-time64 blocks: at the end of next, never carried twice, older ones kept only below a raised minimum
t64 = {'version': '1.2.0', 'download_url': 't120', 'sha256': 'c' * 64, 'platform': gr.TIME64}
p1 = gr.add_time64(dict(v3), None, t64)
assert p1['next'] == [t64] and gr.release_of(p1) == gr.release_of(v3) and list(p1)[-1] == 'device_definition', p1
assert gr.add_time64(gr.place_release(dict(v3), p1), p1, t64) == p1, 'regenerated unchanged'
t64b = dict(t64, version='1.3.0', download_url='t130', min_harmony_version='4.0.0')
p2 = gr.add_time64(gr.place_release(dict(v4), p1), p1, t64b)
assert p2['next'] == [rel4, t64, t64b] and p2['version'] == '1.2.0', p2['next']
p3 = gr.add_time64(gr.place_release(dict(v4, version='1.4.0', download_url='u140'), p2), p2,
                   dict(t64b, version='1.4.0', download_url='t140'))
assert [(n['version'], n.get('platform')) for n in p3['next']] == [('1.4.0', None), ('1.2.0', gr.TIME64),
                                                                   ('1.4.0', gr.TIME64)], p3['next']
# a Hub that does not read "platform" never takes a time64 block: none is newer than the top level
# or than the v4 block of the same minimum
for e in (p1, p2, p3):
    for n in e['next']:
        if n.get('platform'):
            same_min = [b for b in e['next'] if 'platform' not in b and b.get('min_harmony_version') == n.get('min_harmony_version')]
            ref = same_min[0] if same_min else e
            assert gr.version_tuple(n['version']) <= gr.version_tuple(ref['version']), (n, ref)

# catalog_device_definition strips config_fields/commands and keeps only pre-install display fields
full_manifest = {
    'id': 'p',
    'device_definition': {
        'device_type': 'tv',
        'display_name': 'My TV',
        'config_fields': [{'key': 'host', 'label': 'IP', 'type': 'string'}],
        'default_commands': [{'name': 'PowerOn', 'keyCode': 'PLUGIN:p:PowerOn'}],
        'optional_commands': [{'name': 'Mute', 'keyCode': 'PLUGIN:p:Mute'}],
    },
}
assert gr.catalog_device_definition(full_manifest) == {'device_type': 'tv', 'display_name': 'My TV'}
assert gr.catalog_device_definition({'id': 'p', 'device_definition': {}}) is None
assert gr.catalog_device_definition({'id': 'p'}) is None

# a plugin whose "platforms" leaves out v4 has no top-level release: not listed, and no archive needed
with tempfile.TemporaryDirectory() as root:
    for pid, extra in (('a', {}), ('lin', {'platforms': ['linux-arm64']})):
        os.makedirs(os.path.join(root, pid))
        with open(os.path.join(root, pid, 'manifest.json'), 'w') as f:
            json.dump(dict({'id': pid, 'name': pid, 'version': '1.0.0'}, **extra), f)
    os.makedirs(os.path.join(root, 'dist'))
    for name in ('a-plugin.tar.gz', 'lin-plugin-linux-arm64.tar.gz'):
        open(os.path.join(root, 'dist', name), 'wb').close()
    with open(os.path.join(root, 'repository.json'), 'w') as f:
        json.dump({'plugins': []}, f)
    argv, sys.argv = sys.argv, ['gen_repository.py', root, os.path.join(root, 'dist')]
    try:
        gr.main()
    finally:
        sys.argv = argv
    listed = [p['id'] for p in json.load(open(os.path.join(root, 'repository.json')))['plugins']]
    assert listed == ['a'], listed
print('[+] gen_repository top level and next releases: all checks passed')
