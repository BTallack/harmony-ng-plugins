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
t64_old = {'version': '1.3.0', 'download_url': 't130', 'sha256': 'e' * 64, 'min_harmony_version': '4.0.0', 'platform': gr.HUB}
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

# a plugin that never had a v4 release: its first platform's release at the top level, with that
# platform, the others in next, and every one of them needing at least 4.0.1 (3.1.x and 4.0.0 read
# next but not "platform": they would install a binary they cannot run)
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
ALL = ['v4-time64', *LIN]


def built(pid, platforms=ALL):
    return [f'{pid}-plugin-{p}.tar.gz' for p in platforms]


cat = gen([('a', {}), ('lin', {'platforms': LIN}), ('cec', {'platforms': LIN, 'min_harmony_version': '4.1.0'}),
           ('x86', {'platforms': ['linux-x86_64']})],
          built('a') + built('lin', LIN) + built('cec', LIN) + built('x86', ['linux-x86_64']))
assert sorted(cat) == ['a', 'cec', 'lin', 'x86'], sorted(cat)
a = cat['a']
assert a['platform'] == 'v4-time64' and a['min_harmony_version'] == '4.0.1', a
assert a['download_url'].endswith('/a-v1.0.0/a-plugin-v4-time64.tar.gz') and [n['platform'] for n in a['next']] == LIN, a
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

# The v4 platform is no longer built: its last releases stay for the Hubs that run it (Harmony-NG 3.x
# and the 4.0.0 betas). What the Hubs take, as plugin_mgr.c apply_next_release does it:
def takes(entry, version, platform):
    """(version, platform) of the release this Hub installs, or None"""
    aware = version >= '4.0.1'  # checks "platform"

    def runs(r):
        return (gr.version_tuple(r.get('min_harmony_version')) <= gr.version_tuple(version)
                and (not aware or r.get('platform', 'v4') in (platform, 'any')))
    best = None
    for n in gr.next_blocks(entry) if version > '3.0.0' else []:
        if runs(n) and (best is None or gr.version_tuple(n['version']) > gr.version_tuple(best['version'])):
            best = n
    if best and (not runs(entry) or gr.version_tuple(best['version']) > gr.version_tuple(entry['version'])):
        entry = best
    return (entry['version'], entry.get('platform', 'v4')) if runs(entry) else None


def hubs(entry):
    return [takes(entry, *hub) for hub in (('3.0.0', 'v4'), ('3.1.2', 'v4'), ('4.0.0', 'v4'), ('4.0.1', 'v4-time64'),
                                           ('4.1.0', 'v4-time64'), ('4.1.0', 'linux-armhf'))]


def release(version, platform=None, minimum=None):
    r = {'version': version, 'download_url': f'{version}{platform}', 'sha256': 'a' * 64}
    if minimum:
        r['min_harmony_version'] = minimum
    if platform:
        r['platform'] = platform
    return r


# as repository.json has them: v4 releases for 3.x and for 4.0.0, and the platforms of both
old = {'id': 'p', 'name': 'old name', **release('1.4.0'),
       'next': [release('1.6.0', None, '4.0.0')] + [release(v, p, m) for p in ALL for v, m in (('1.4.0', None), ('1.6.0', '4.0.0'))]}
v4_releases = [gr.release_of(old), old['next'][0]]
before = hubs(old)
assert before == [('1.4.0', 'v4'), ('1.4.0', 'v4'), ('1.6.0', 'v4'), ('1.6.0', 'v4-time64'), ('1.6.0', 'v4-time64'),
                  ('1.6.0', 'linux-armhf')], before
same = gen([('p', {'version': '1.6.0', 'min_harmony_version': '4.0.0'})], built('p'), [old])['p']
assert hubs(same) == before and len(same['next']) == len(old['next']) and same['name'] == 'p', same
for extra in ({'min_harmony_version': '4.0.0'}, {}):
    new = gen([('p', {'version': '1.7.0', **extra})], built('p'), [same])['p']
    assert hubs(new) == before[:3] + [('1.7.0', 'v4-time64'), ('1.7.0', 'v4-time64'), ('1.7.0', 'linux-armhf')], hubs(new)
    assert [gr.release_of(new), new['next'][0]] == v4_releases, new
    assert all(n['min_harmony_version'] == '4.0.1' for n in new['next'] if n['version'] == '1.7.0'), new
    assert gen([('p', {'version': '1.7.0', **extra})], built('p'), [new])['p'] == new, 'regenerated unchanged'
# the next release replaces the one with the same minimum; a higher minimum keeps it for the Hubs below
newer = gen([('p', {'version': '1.8.0'})], built('p'), [new])['p']
assert '1.7.0' not in [n['version'] for n in newer['next']] and hubs(newer)[:3] == before[:3], newer
higher = gen([('p', {'version': '2.0.0', 'min_harmony_version': '4.1.0'})], built('p'), [newer])['p']
assert hubs(higher) == before[:3] + [('1.8.0', 'v4-time64'), ('2.0.0', 'v4-time64'), ('2.0.0', 'linux-armhf')], hubs(higher)
# a new plugin: nothing for the Hubs that do not check the platform
assert hubs(a) == [None] * 3 + [('1.0.0', 'v4-time64'), ('1.0.0', 'v4-time64'), ('1.0.0', 'linux-armhf')], hubs(a)

# no archive for any of its platforms (a build for the Hub only): not listed, no error
assert gen([('a', {}), ('lin', {'platforms': LIN})], built('a', ['v4-time64'])).keys() == {'a'}
# a plugin the local build left out is not listed; without SKIPPED_PLUGINS its missing archive is an error
os.environ['SKIPPED_PLUGINS'] = 'b'
assert gen([('a', {}), ('b', {})], built('a')).keys() == {'a'}
del os.environ['SKIPPED_PLUGINS']
try:
    gen([('a', {}), ('b', {})], built('a') + built('b', LIN))
    raise AssertionError('a missing archive went unnoticed')
except SystemExit as e:
    assert 'missing archive' in str(e), e
print('[+] gen_repository top level and next releases: all checks passed')
