#!/usr/bin/env python3
"""gen_repository.py keeps the release every Hub runs at the top level and the releases that need
a newer Harmony-NG in "next": run from run_host_tests.sh."""
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tarfile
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
# A data-only remote plugin keeps "platform": "any" (a v4-time64 Hub takes it too) and gets no
# v4-time64 block: one archive for every Hub
with tempfile.TemporaryDirectory() as tmp:
    root, dist = Path(tmp) / "repo", Path(tmp) / "dist"
    (root / "ps3-bd-remote").mkdir(parents=True)
    dist.mkdir()
    raw = (Path(__file__).resolve().parents[1] / "ps3-bd-remote" / "manifest.json").read_bytes()
    (root / "ps3-bd-remote" / "manifest.json").write_bytes(raw)
    (root / "repository.json").write_text('{"repo_name": "t", "plugins": []}')
    with tarfile.open(dist / "ps3-bd-remote-plugin.tar.gz", "w:gz") as tar:
        member = tarfile.TarInfo("manifest.json")
        member.size = len(raw)
        tar.addfile(member, io.BytesIO(raw))
    argv, sys.argv = sys.argv, ["gen_repository.py", str(root), str(dist)]
    try:
        gr.main()
    finally:
        sys.argv = argv
    [entry] = json.loads((root / "repository.json").read_text())["plugins"]
    assert entry["id"] == "ps3-bd-remote" and entry["kind"] == "remote" and entry["platform"] == "any", entry
    assert "next" not in entry and "device_definition" not in entry, entry
    version = json.loads(raw)["version"]
    assert entry["download_url"].endswith(f"/ps3-bd-remote-v{version}/ps3-bd-remote-plugin.tar.gz"), entry
    assert entry["unpacked_bytes"] == len(raw) and "download_bytes" not in entry, entry

# a data-only release that raises the minimum: the release before it stays for the Hubs below, and
# every release keeps its own "platform" and "unpacked_bytes"
any1 = dict(v4, platform='any', unpacked_bytes=100, version='1.2.0', min_harmony_version='4.0.2')
any2 = dict(any1, version='1.3.0', min_harmony_version='4.2.0', unpacked_bytes=200, download_url='a130', sha256='d' * 64)
a = gr.place_release(dict(any2), any1)
assert gr.release_of(a) == gr.release_of(any1) and a['next'] == [gr.release_of(any2)], a
assert (a['platform'], a['unpacked_bytes']) == ('any', 100), a
assert (a['next'][0]['platform'], a['next'][0]['unpacked_bytes']) == ('any', 200), a
assert gr.place_release(dict(any2), a) == a, 'regenerated unchanged'
a3 = gr.place_release(dict(any2, version='1.4.0', min_harmony_version='4.3.0'), a)
assert a3['version'] == '1.2.0' and [n['version'] for n in a3['next']] == ['1.3.0', '1.4.0'], a3
# a v4 plugin that becomes data only: its v4 release stays at the top level, with no "platform"
b = gr.place_release(dict(any2), v4)
assert gr.release_of(b) == gr.release_of(v4) and 'platform' not in b and 'unpacked_bytes' not in b, b
assert b['next'] == [gr.release_of(any2)], b
# a compiled plugin (v4 + v4-time64 + linux-arm64) that becomes data only with a higher minimum:
# older platform releases stay in "next" for Hubs/boxes below the new minimum, and a block already
# at or above the new minimum is not kept
t64_old = {'version': '1.3.0', 'download_url': 't130', 'sha256': 'e' * 64, 'min_harmony_version': '4.0.0', 'platform': gr.TIME64}
arm_old = {'version': '1.3.0', 'download_url': 'l130', 'sha256': 'f' * 64, 'min_harmony_version': '4.0.0', 'platform': 'linux-arm64'}
x64_hi = {'version': '1.3.5', 'download_url': 'x135', 'sha256': '1' * 64, 'min_harmony_version': '4.2.0', 'platform': 'linux-x86_64'}
comp_prev = dict(v4, version='1.3.0', min_harmony_version='4.0.0', next=[t64_old, arm_old, x64_hi])
any_new = dict(any2, version='1.4.0', min_harmony_version='4.2.0', unpacked_bytes=250, download_url='a140', sha256='2' * 64)
c = gr.place_release(dict(any_new), comp_prev)
assert c['version'] == '1.3.0' and 'platform' not in c and 'unpacked_bytes' not in c, c
assert c['next'] == [gr.release_of(any_new), t64_old, arm_old], c
assert gr.place_release(dict(any_new), c) == c, 'v4-to-any with platform blocks regenerated unchanged'
# a platform-only plugin (linux-arm64 at top level) that becomes data only with a higher minimum:
# the new "any" release goes at top level and the older linux-arm64 release stays in "next"
plat_prev = {'id': 'p', 'version': '1.3.0', 'download_url': 'l130', 'sha256': 'f' * 64,
             'min_harmony_version': '4.0.0', 'platform': 'linux-arm64'}
d = gr.place_release(dict(any_new), plat_prev)
assert gr.release_of(d) == gr.release_of(any_new) and d['next'] == [
    {'version': '1.3.0', 'download_url': 'l130', 'sha256': 'f' * 64, 'min_harmony_version': '4.0.0', 'platform': 'linux-arm64'}
], d
assert gr.place_release(dict(any_new), d) == d, 'platform-only-to-any regenerated unchanged'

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

# a plugin whose "platforms" leaves out v4 (hdmi-cec): its first platform's release at the top level,
# with that platform, the others in next, and every one of them needing at least 4.0.1 (3.1.x and
# 4.0.0 read next but not "platform": they would install a Linux binary); plugins with a v4 release
# keep their v4 top level
def gen(manifests, archives, previous=None):
    with tempfile.TemporaryDirectory() as root:
        for pid, extra in manifests:
            os.makedirs(os.path.join(root, pid))
            with open(os.path.join(root, pid, 'manifest.json'), 'w') as f:
                json.dump(dict({'id': pid, 'name': pid, 'version': '1.0.0'}, **extra), f)
        os.makedirs(os.path.join(root, 'dist'))
        for name in archives:
            with open(os.path.join(root, 'dist', name), 'wb') as f:
                f.write(name.encode())
        with open(os.path.join(root, 'repository.json'), 'w') as f:
            json.dump({'plugins': previous or []}, f)
        argv, sys.argv = sys.argv, ['gen_repository.py', root, os.path.join(root, 'dist')]
        try:
            gr.main()
        finally:
            sys.argv = argv
        return {p['id']: p for p in json.load(open(os.path.join(root, 'repository.json')))['plugins']}


LIN = ['linux-arm64', 'linux-armhf', 'linux-x86_64']
cat = gen([('a', {}), ('lin', {'platforms': LIN}), ('cec', {'platforms': LIN, 'min_harmony_version': '4.1.0'}),
           ('x86', {'platforms': ['linux-x86_64']})],
          ['a-plugin.tar.gz', 'a-plugin-linux-arm64.tar.gz'] + [f'lin-plugin-{p}.tar.gz' for p in LIN] +
          [f'cec-plugin-{p}.tar.gz' for p in LIN] + ['x86-plugin-linux-x86_64.tar.gz'])
assert sorted(cat) == ['a', 'cec', 'lin', 'x86'], sorted(cat)
a = cat['a']
assert 'platform' not in a and a['download_url'].endswith('/a-v1.0.0/a-plugin.tar.gz'), a
assert [n['platform'] for n in a['next']] == ['linux-arm64'], a['next']
lin = cat['lin']
assert lin['platform'] == 'linux-arm64' and lin['min_harmony_version'] == '4.0.1', lin
assert lin['download_url'].endswith('/lin-v1.0.0/lin-plugin-linux-arm64.tar.gz'), lin
assert lin['sha256'] == hashlib.sha256(b'lin-plugin-linux-arm64.tar.gz').hexdigest(), lin
assert [(n['platform'], n.get('min_harmony_version')) for n in lin['next']] == [('linux-armhf', '4.0.1'), ('linux-x86_64', '4.0.1')], lin['next']
# a higher minimum of its own stays; one platform only: no next
assert cat['cec']['min_harmony_version'] == '4.1.0' and all(n['min_harmony_version'] == '4.1.0' for n in cat['cec']['next'])
x86 = cat['x86']
assert x86['platform'] == 'linux-x86_64' and 'next' not in x86 and x86['min_harmony_version'] == '4.0.1', x86
# regenerated over its own output: unchanged
assert gen([('lin', {'platforms': LIN})], [f'lin-plugin-{p}.tar.gz' for p in LIN], [lin])['lin'] == lin


def releases(e):
    return [e] + gr.next_blocks(e)


def below_platform_aware(e):
    """the releases of e a Hub that does not check "platform" (4.0.0 and older) would take"""
    return [r for r in releases(e) if gr.version_tuple(r.get('min_harmony_version')) < gr.version_tuple('4.0.1')]


for e in (lin, cat['cec'], x86):
    assert not below_platform_aware(e), e

# the minimum rises (1.1.0 needs 4.2.0): the 1.0.0 release of every platform stays for the boxes
# below it, the top level's platform (linux-arm64) too, and none of them below 4.0.1
LIN_ARCHIVES = [f'lin-plugin-{p}.tar.gz' for p in LIN]
lin11 = gen([('lin', {'platforms': LIN, 'version': '1.1.0', 'min_harmony_version': '4.2.0'})], LIN_ARCHIVES, [lin])['lin']
assert (lin11['version'], lin11['platform'], lin11['min_harmony_version']) == ('1.1.0', 'linux-arm64', '4.2.0'), lin11
assert sorted((n['platform'], n['version'], n['min_harmony_version']) for n in lin11['next']) == [
    ('linux-arm64', '1.0.0', '4.0.1'), ('linux-armhf', '1.0.0', '4.0.1'), ('linux-armhf', '1.1.0', '4.2.0'),
    ('linux-x86_64', '1.0.0', '4.0.1'), ('linux-x86_64', '1.1.0', '4.2.0')], lin11['next']
assert not below_platform_aware(lin11), lin11

# the plugin gains a v4 release (1.1.0, needing 4.2.0): the old linux-arm64 top level is not carried
# forward as a release every Hub runs; it stays as a linux-arm64 block, with its platform
lin_v4 = gen([('lin', {'platforms': ['v4'] + LIN, 'version': '1.1.0', 'min_harmony_version': '4.2.0'})],
             ['lin-plugin.tar.gz'] + LIN_ARCHIVES, [lin])['lin']
assert 'platform' not in lin_v4 and lin_v4['download_url'].endswith('/lin-v1.1.0/lin-plugin.tar.gz'), lin_v4
assert lin_v4['min_harmony_version'] == '4.2.0', lin_v4
for n in gr.next_blocks(lin_v4):
    assert n.get('platform', '').startswith('linux-') and 'linux' in n['download_url'], n
    assert gr.version_tuple(n['min_harmony_version']) >= gr.version_tuple('4.0.1'), n
assert ('linux-arm64', '1.0.0') in [(n['platform'], n['version']) for n in lin_v4['next']], lin_v4['next']

# no archive for any of its platforms (ci.yml builds the v4 archives only): not listed, no error
assert gen([('a', {}), ('lin', {'platforms': LIN})], ['a-plugin.tar.gz']).keys() == {'a'}
# a plugin the local build left out is not listed; without SKIPPED_PLUGINS its missing archive is an error
os.environ['SKIPPED_PLUGINS'] = 'b'
assert gen([('a', {}), ('b', {})], ['a-plugin.tar.gz']).keys() == {'a'}
del os.environ['SKIPPED_PLUGINS']
try:
    gen([('a', {}), ('b', {})], ['a-plugin.tar.gz'])
    raise AssertionError('a missing archive went unnoticed')
except SystemExit as e:
    assert 'missing archive' in str(e), e
print('[+] gen_repository top level and next releases: all checks passed')
