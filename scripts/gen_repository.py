#!/usr/bin/env python3
"""Write repository.json from every <plugin>/manifest.json.

Usage: gen_repository.py <repo root> <archives dir>

<archives dir> holds <id>-plugin.tar.gz for each plugin: the archives just built (local test),
or the assets downloaded from the published releases (release workflow). Each entry gets the
SHA-256 of its archive; the Hub refuses a marketplace download whose SHA-256 differs.
Release tags are <id>-v<version>.

The top level of an entry is the release every Hub can run: Hubs on Harmony-NG 3.0.0 and older
read nothing else. When a release raises min_harmony_version, the top level keeps the previous
release (the last one without that minimum) and the new one goes into "next", a list of release
blocks (version, download_url, sha256, min_harmony_version). A Hub that knows "next" takes the
newest block whose minimum it meets (iranl/harmony-ng#305). Later releases with the same minimum
replace their block; a higher minimum adds one.

A manifest with "platform": "any" (data only, no binary) keeps that platform in its entry, next to
"unpacked_bytes" (the size of its files once unpacked): one archive for every Hub. Its releases move
to the top level and "next" as v4 ones do, and keep both fields there.

<id>-plugin-v4-time64.tar.gz (build_plugins.sh with PLATFORM=v4-time64), when there, adds a release
block with "platform": "v4-time64" at the end of "next": a Hub on that platform takes it, one on v4
refuses it (harmony-ng plugin_mgr.c release_block_ok). Hubs older than that check do not read
"platform": they take a block only when its version is newer than the top level's, and a time64
block never is (same manifest version as the v4 release, or an older one kept for a lower minimum).

A plugin whose manifest "platforms" leaves out v4 (hdmi-cec: Linux only) has no release every Hub
runs. Its top level is the release of its first platform with an archive, in EXTRA_PLATFORMS
order (not the manifest's), with that "platform", and its other platforms go into "next". A box
on another of its platforms takes its own block (plugin_mgr.c apply_next_release: the top level
is not for it). Every release of such a plugin, the top level
and each block, needs at least 4.0.1, the first Harmony-NG that checks "platform": 3.0.0 and older
read only the top level, and 3.1.x and 4.0.0 read "next" without checking "platform", so without
that minimum they would take a Linux block and install a Linux binary
(Harmony-NG/harmony-ng-plugins#80, #83).

When the minimum of a platform release rises, the older release of that platform stays in "next"
for the boxes below the new minimum, as for v4. A top level with a "platform" counts as such a
release, and never as one every Hub runs when the plugin later gains a v4 release.
"""
import glob
import hashlib
import json
import os
import sys
import tarfile

BASE = 'https://github.com/Harmony-NG/harmony-ng-plugins'
RELEASE_KEYS = ('version', 'download_url', 'sha256', 'min_harmony_version')
PLATFORM_KEYS = RELEASE_KEYS + ('platform',)
# the fields of a release every Hub runs: "platform" is there only as "any"
HUB_KEYS = RELEASE_KEYS + ('platform', 'unpacked_bytes')
CATALOG_DD_KEYS = ('device_type', 'display_name')
TIME64 = 'v4-time64'
EXTRA_PLATFORMS = (TIME64, 'linux-arm64', 'linux-armhf', 'linux-x86_64')
# the first Harmony-NG that checks "platform" (release blocks and manifests): every release of a
# plugin without a v4 release needs at least this, or an older Hub installs a Linux binary
PLATFORM_AWARE = '4.0.1'


def next_blocks(entry):
    nexts = (entry or {}).get('next') or []
    return [n for n in ([nexts] if isinstance(nexts, dict) else nexts) if isinstance(n, dict)]


def version_tuple(v):
    return tuple(int(x) for x in str(v or '').lstrip('v').split('.') if x)


def for_every_hub(release):
    """A v4 release (no "platform") or a data-only one"""
    return release.get('platform') in (None, 'any')


def release_of(entry):
    return {k: entry[k] for k in HUB_KEYS if k in entry}


def platform_releases(entry):
    """The platform releases of an entry: its "next" blocks with a "platform", and its top level
    when that has one (a plugin without a v4 release)"""
    blocks = [n for n in next_blocks(entry) if n.get('platform')]
    if (entry or {}).get('platform'):
        blocks.append({k: entry[k] for k in PLATFORM_KEYS if k in entry})
    return blocks


def kept_platform_releases(prev, platform, new_min):
    """The releases of prev for platform with a lower minimum than new_min: they stay for the
    boxes below it"""
    return [n for n in platform_releases(prev) if n.get('platform') == platform
            and version_tuple(n.get('min_harmony_version')) < new_min]


def raise_minimum(entry, minimum):
    """Every release of entry (top level and "next") with at least minimum"""
    for r in [entry] + next_blocks(entry):
        if version_tuple(r.get('min_harmony_version')) < version_tuple(minimum):
            r['min_harmony_version'] = minimum
    return entry


def catalog_device_definition(manifest):
    """Keep only pre-install display fields from device_definition; the Hub reads the rest from
    the installed plugin's manifest.json."""
    dd = (manifest or {}).get('device_definition')
    if not isinstance(dd, dict):
        return None
    slim = {k: dd[k] for k in CATALOG_DD_KEYS if k in dd}
    return slim or None


def place_release(entry, prev):
    """entry (the new release at the top level) with the release every Hub runs at the top level
    and the releases that need a newer Harmony-NG in "next", from the previous entry of the id"""
    new_min = version_tuple(entry.get('min_harmony_version'))
    if not prev or not new_min:
        return entry
    # a data-only release has no platform archives, so add_platform_block never runs: carry forward
    # older platform blocks with a lower minimum here (v4-time64, linux-*)
    extra = ([b for plat in EXTRA_PLATFORMS for b in kept_platform_releases(prev, plat, new_min)]
             if entry.get('platform') == 'any' else [])
    if not for_every_hub(prev) or version_tuple(release_of(prev).get('min_harmony_version')) >= new_min:
        if not extra:
            return entry
        placed = {k: v for k, v in entry.items() if k not in ('next', 'device_definition')}
        placed['next'] = extra
        if 'device_definition' in entry:
            placed['device_definition'] = entry['device_definition']
        return placed
    top = release_of(prev)
    nexts = [n for n in next_blocks(prev) if for_every_hub(n) and version_tuple(n.get('min_harmony_version')) < new_min]
    # the entry's order, with the top level's release fields; "next" before device_definition
    placed = {k: top[k] if k in HUB_KEYS else v for k, v in entry.items() if k not in HUB_KEYS or k in top}
    placed.update({k: v for k, v in top.items() if k not in placed})
    placed['next'] = nexts + [release_of(entry)] + extra
    if 'device_definition' in placed:
        placed['device_definition'] = placed.pop('device_definition')
    return placed


def add_platform_block(entry, prev, block, platform):
    """Add a platform-specific release block at the end of entry's "next", keeping blocks of prev
    for the same platform with a lower minimum."""
    new_min = version_tuple(block.get('min_harmony_version'))
    non_plat = [n for n in next_blocks(entry) if 'platform' not in n]
    other_plat = [n for n in next_blocks(entry) if n.get('platform') not in (None, platform)]
    kept = kept_platform_releases(prev, platform, new_min)
    placed = {k: v for k, v in entry.items() if k not in ('next', 'device_definition')}
    placed['next'] = non_plat + other_plat + kept + [block]
    if 'device_definition' in entry:
        placed['device_definition'] = entry['device_definition']
    return placed


def add_time64(entry, prev, block):
    """The v4-time64 release block at the end of entry's "next", after the time64 blocks of prev
    with a lower minimum (as place_release keeps v4 releases for Hubs below a raised minimum)"""
    return add_platform_block(entry, prev, block, TIME64)


def main():
    root, archives = sys.argv[1], sys.argv[2]
    repo_path = os.path.join(root, 'repository.json')
    repo = json.load(open(repo_path, encoding='utf-8-sig'))
    previous = {p['id']: p for p in repo.get('plugins', []) if isinstance(p, dict) and 'id' in p}
    # what a local build left out (build_plugins.sh, a missing toolchain); never set for a release
    skipped = os.environ.get('SKIPPED_PLUGINS', '').split()
    plugins = []
    for mpath in sorted(glob.glob(os.path.join(root, '*', 'manifest.json'))):
        m = json.load(open(mpath, encoding='utf-8-sig'))
        pid = m['id']
        if os.path.basename(os.path.dirname(mpath)) != pid:
            sys.exit(f'{mpath}: id "{pid}" does not match its directory')
        if pid in skipped:
            print(f'[-] {pid}: not built here, not listed')
            continue
        platforms = m.get('platforms', ['v4'])
        blocks = []
        for plat in EXTRA_PLATFORMS:
            plat_archive = os.path.join(archives, f'{pid}-plugin-{plat}.tar.gz')
            if os.path.isfile(plat_archive):
                block = {'version': m['version'],
                         'download_url': f'{BASE}/releases/download/{pid}-v{m["version"]}/{pid}-plugin-{plat}.tar.gz'}
                with open(plat_archive, 'rb') as f:
                    block['sha256'] = hashlib.sha256(f.read()).hexdigest()
                if 'min_harmony_version' in m:
                    block['min_harmony_version'] = m['min_harmony_version']
                block['platform'] = plat
                blocks.append(block)
        # min_harmony_version too: an older Hub decides before it downloads the archive
        entry = {k: m[k] for k in ('id', 'kind', 'name', 'version', 'min_harmony_version', 'author', 'description') if k in m}
        entry['homepage'] = f'{BASE}/tree/main/{pid}'
        if 'v4' in platforms:
            archive = os.path.join(archives, f'{pid}-plugin.tar.gz')
            if not os.path.isfile(archive):
                sys.exit(f'missing archive {archive}')
            entry['download_url'] = f'{BASE}/releases/download/{pid}-v{m["version"]}/{pid}-plugin.tar.gz'
            with open(archive, 'rb') as f:
                entry['sha256'] = hashlib.sha256(f.read()).hexdigest()
            if m.get('platform') == 'any':
                # data only (manifest.json alone): every platform takes the one archive. Without it a
                # Hub reads "v4", and a v4-time64 Hub would refuse it.
                entry['platform'] = 'any'
                with tarfile.open(archive) as tar:
                    entry['unpacked_bytes'] = sum(member.size for member in tar)
        else:
            # no release every Hub runs: the first platform with an archive, in EXTRA_PLATFORMS
            # order, at the top level, for a Harmony-NG that reads "platform" only
            if not blocks:
                # a build of the v4 archives only (ci.yml): nothing to list it with
                print(f'[-] {pid}: no archive for any of its platforms ({", ".join(platforms)}), not listed')
                continue
            top = blocks.pop(0)
            entry.update(top)
            raise_minimum(entry, PLATFORM_AWARE)
            # older releases of the top level's platform, for the boxes below a raised minimum
            kept = kept_platform_releases(previous.get(pid), top['platform'],
                                          version_tuple(entry['min_harmony_version']))
            if kept:
                entry['next'] = kept
            print(f'[+] {pid}: no v4 release, top level {top["platform"]}')
        dd = catalog_device_definition(m)
        if dd:
            entry['device_definition'] = dd
        placed = place_release(entry, previous.get(pid)) if 'v4' in platforms else entry
        for block in blocks:
            placed = add_platform_block(placed, previous.get(pid), block, block['platform'])
        if 'v4' not in platforms:
            raise_minimum(placed, PLATFORM_AWARE)
        plugins.append(placed)
    repo['plugins'] = plugins
    with open(repo_path, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(repo, f, indent=2, ensure_ascii=False)
        f.write('\n')
    for p in plugins:
        print(f"[+] {p['id']} {p['version']} sha256 {p['sha256']}")


if __name__ == '__main__':
    main()
