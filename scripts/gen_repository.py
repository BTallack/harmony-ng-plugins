#!/usr/bin/env python3
"""Write repository.json from every <plugin>/manifest.json.

Usage: gen_repository.py <repo root> <archives dir>

<archives dir> holds <id>-plugin-<platform>.tar.gz of each plugin (<id>-plugin.tar.gz of a data-only
one): the archives just built (local test), or the assets downloaded from the published releases
(release workflow). Each release gets the SHA-256 of its archive; the Hub refuses a marketplace
download whose SHA-256 differs. Release tags are <id>-v<version>.

An entry has one release at its top level and the others in "next", a list of release blocks
(version, download_url, sha256, min_harmony_version, platform). A Hub takes the newest release whose
minimum it meets and whose platform is its own (iranl/harmony-ng#305). Hubs on Harmony-NG 3.0.0 and
older read only the top level.

The platform v4 (no "platform": Harmony-NG 3.x and the 4.0.0 betas) is no longer built. Its last
releases stay as they are in the previous repository.json, at the top level and in "next", so those
Hubs can still install them. They get no newer ones: 3.1.x and 4.0.0 read "next" without checking
"platform", and take a block when its version is newer than the v4 release. So a platform release that
is newer than the last v4 one needs at least 4.0.1, the first Harmony-NG that checks it.

A manifest with "platform": "any" (data only, no binary) keeps that platform in its entry, next to
"unpacked_bytes" (the size of its files once unpacked): one archive for every Hub. Its releases move
to the top level and "next" as v4 ones do, and keep both fields there.

A plugin that never had a v4 release has the release of its first platform with an archive at the top
level, in PLATFORMS order (not the manifest's), with that "platform", and its other platforms in
"next". A box on another of its platforms takes its own block (plugin_mgr.c apply_next_release: the
top level is not for it). Every release of such a plugin needs at least 4.0.1, for the same reason
(Harmony-NG/harmony-ng-plugins#80, #83).

When the minimum of a platform release rises, the older release of that platform stays in "next"
for the boxes below the new minimum. A top level with a "platform" counts as such a release.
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
HUB = 'v4-time64'
PLATFORMS = (HUB, 'linux-arm64', 'linux-armhf', 'linux-x86_64')
# the first Harmony-NG that checks "platform" (release blocks and manifests): every release of a
# plugin without a v4 release, and every one newer than its v4 release, needs at least this, or an
# older Hub installs a binary it cannot run
PLATFORM_AWARE = '4.0.1'


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def next_blocks(entry):
    nexts = (entry or {}).get('next') or []
    return [n for n in ([nexts] if isinstance(nexts, dict) else nexts) if isinstance(n, dict)]


def version_tuple(v):
    return tuple(int(x) for x in str(v or '').lstrip('v').split('.') if x)


def for_every_hub(release):
    """A v4 release (no "platform", no longer built) or a data-only one"""
    return release.get('platform') in (None, 'any')


def release_of(entry):
    return {k: entry[k] for k in HUB_KEYS if k in entry}


def with_release(entry, release):
    """entry with the fields of this release at its top level, in the entry's order"""
    placed = {k: release[k] if k in HUB_KEYS else v for k, v in entry.items() if k not in HUB_KEYS or k in release}
    return {**placed, **release}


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
    extra = ([b for plat in PLATFORMS for b in kept_platform_releases(prev, plat, new_min)]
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
    # "next" before device_definition
    placed = with_release(entry, top)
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


def place_platforms(entry, prev, blocks):
    """entry with these platform releases. The releases of prev that every Hub
    runs stay as they are; without any the first block goes to the top level."""
    kept = [release_of(r) for r in [prev or {}] + next_blocks(prev) if r.get('version') and for_every_hub(r)]
    if kept:
        newest = max(version_tuple(r['version']) for r in kept)
        for block in blocks:
            if version_tuple(block['version']) > newest:
                raise_minimum(block, PLATFORM_AWARE)
        entry = with_release(entry, kept[0])
        if kept[1:]:
            entry['next'] = kept[1:]
    else:
        for block in blocks:
            raise_minimum(block, PLATFORM_AWARE)
        top, *blocks = blocks
        entry = with_release(entry, top)
        older = kept_platform_releases(prev, top['platform'], version_tuple(top['min_harmony_version']))
        if older:
            entry['next'] = older
    for block in blocks:
        entry = add_platform_block(entry, prev, block, block['platform'])
    return entry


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
        prev = previous.get(pid)
        release = f'{BASE}/releases/download/{pid}-v{m["version"]}'
        # min_harmony_version too: an older Hub decides before it downloads the archive
        keys = ('id', 'kind', 'name', 'version', 'min_harmony_version', 'author', 'description')
        entry = {k: m[k] for k in keys if k in m}
        entry['homepage'] = f'{BASE}/tree/main/{pid}'
        dd = catalog_device_definition(m)
        if m.get('platform') == 'any':
            # data only (manifest.json alone): every platform takes the one archive. Without the field
            # a Hub reads "v4", and refuses it.
            archive = os.path.join(archives, f'{pid}-plugin.tar.gz')
            if not os.path.isfile(archive):
                sys.exit(f'missing archive {archive}')
            entry.update(download_url=f'{release}/{pid}-plugin.tar.gz', sha256=sha256(archive), platform='any')
            with tarfile.open(archive) as tar:
                entry['unpacked_bytes'] = sum(member.size for member in tar)
            if dd:
                entry['device_definition'] = dd
            plugins.append(place_release(entry, prev))
            continue
        platforms = m.get('platforms', PLATFORMS)
        blocks = []
        for plat in PLATFORMS:
            archive = os.path.join(archives, f'{pid}-plugin-{plat}.tar.gz')
            if plat in platforms and os.path.isfile(archive):
                block = {'version': m['version'], 'download_url': f'{release}/{pid}-plugin-{plat}.tar.gz',
                         'sha256': sha256(archive)}
                if 'min_harmony_version' in m:
                    block['min_harmony_version'] = m['min_harmony_version']
                block['platform'] = plat
                blocks.append(block)
            elif plat == HUB and plat in platforms:
                sys.exit(f'missing archive {archive}')
        if not blocks:
            # a build for the Hub only: nothing to list it with
            print(f'[-] {pid}: no archive for any of its platforms ({", ".join(platforms)}), not listed')
            continue
        placed = place_platforms(entry, prev, blocks)
        if dd:
            placed['device_definition'] = dd
        plugins.append(placed)
    repo['plugins'] = plugins
    with open(repo_path, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(repo, f, indent=2, ensure_ascii=False)
        f.write('\n')
    for p in plugins:
        print(f"[+] {p['id']} {p['version']} sha256 {p['sha256']}")


if __name__ == '__main__':
    main()
