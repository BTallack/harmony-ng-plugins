#!/usr/bin/env python3
"""Release every plugin version that has no GitHub release yet (release.yml).

Usage: publish_releases.py <built archives dir> <released archives dir>

Reads <plugin>/manifest.json of this checkout. A version without a release <id>-v<version> gets one
with the archives of <built archives dir>; a release that lacks one of its platforms' archives gets
it added. An archive that is published is never replaced.

<released archives dir> gets the published archives of every version: gen_repository.py takes their
SHA-256, not the one of this build. One request lists all releases with the SHA-256 of their files
(a request per plugin would use up the 1000 per hour of a workflow after a few runs). A built archive
with the published SHA-256 is copied, any other one is downloaded from its public address, which is no
API request, and checked.

Needs gh (GH_TOKEN), curl, GITHUB_REPOSITORY and GITHUB_SHA.
"""
import glob
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

REPO = os.environ['GITHUB_REPOSITORY']
EXTRA_PLATFORMS = ('v4-time64', 'linux-arm64', 'linux-armhf', 'linux-x86_64')
# seconds before the next try, for GitHub's 5xx answers
WAITS = [float(s) for s in os.environ.get('PUBLISH_WAITS', '5 15 45').split()]


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def archives_of(manifest):
    """The archive names of a plugin: of its manifest "platforms", or of every one. A data-only plugin
    ("platform": "any") has one archive for every Hub, the v4 build's."""
    if manifest.get('platform') == 'any':
        platforms = ['v4']
    else:
        platforms = manifest.get('platforms', ['v4', *EXTRA_PLATFORMS])
    pid = manifest['id']
    return [f'{pid}-plugin.tar.gz' if p == 'v4' else f'{pid}-plugin-{p}.tar.gz' for p in platforms]


def list_releases():
    """{tag: {archive name: SHA-256}} of the published releases. A half uploaded file is not there yet."""
    for wait in [*WAITS, None]:
        run = subprocess.run(['gh', 'api', '--paginate', f'repos/{REPO}/releases?per_page=100', '--jq',
                              '.[] | select(.draft | not) | {tag: .tag_name, assets: [.assets[]'
                              ' | select(.state == "uploaded") | {name, digest}]}'],
                             stdout=subprocess.PIPE, text=True)
        if run.returncode == 0:
            releases = [json.loads(line) for line in run.stdout.splitlines() if line.strip()]
            return {r['tag']: {a['name']: (a['digest'] or '').removeprefix('sha256:') for a in r['assets']}
                    for r in releases}
        if wait is None:
            sys.exit('[!] the releases cannot be read')
        time.sleep(wait)


def publish(manifest, names, built, releases):
    """The release of this version with all of its archives; returns {archive name: SHA-256}"""
    tag = f'{manifest["id"]}-v{manifest["version"]}'
    for wait in [*WAITS, None]:
        there = releases.get(tag)
        missing = [n for n in names if n not in (there or {})]
        if not missing:
            return {n: there[n] for n in names}
        paths = [os.path.join(built, n) for n in missing]
        if not all(map(os.path.isfile, paths)):
            sys.exit(f'[!] {tag} lacks {", ".join(missing)}, which this run did not build (it builds the plugins'
                     ' that changed): run "Build & Test Plugins" on main by hand, that builds all of them')
        ours = {n: sha256(p) for n, p in zip(missing, paths)}
        if there is None:
            notes = f'{manifest["id"]} {manifest["version"]}\n\n'
            notes += ''.join(f'SHA-256 of {n}: `{s}`\n' for n, s in ours.items())
            notes += f'\nBuilt from {os.environ["GITHUB_SHA"]}.\n'
            cmd = ['gh', 'release', 'create', tag, *paths, '--target', os.environ['GITHUB_SHA'],
                   '--title', f'{manifest["id"]} {manifest["version"]}', '--notes', notes]
            done = f'released {tag}'
        else:
            # --clobber: only for what an upload that broke off left behind, none of these is published
            cmd = ['gh', 'release', 'upload', tag, *paths, '--clobber']
            done = f'{tag}: {", ".join(missing)} added'
        if subprocess.run(cmd).returncode == 0:
            print(f'::notice::{done}', flush=True)
            return {n: ours.get(n) or there[n] for n in names}
        if wait is None:
            sys.exit(f'[!] {tag} was not published')
        # it may be there all the same, whole or in part
        time.sleep(wait)
        releases = list_releases()


def fetch(tag, name, digest, built, released):
    """The published archive, from this build when that is the same one"""
    source, target = os.path.join(built, name), os.path.join(released, name)
    if os.path.isfile(source) and sha256(source) == digest:
        shutil.copyfile(source, target)
        return False
    subprocess.run(['curl', '-fsSL', '--retry', '5', '--retry-all-errors', '-o', target,
                    f'https://github.com/{REPO}/releases/download/{tag}/{name}'], check=True)
    if digest and sha256(target) != digest:
        sys.exit(f'[!] {tag}: {name} is not the file that GitHub lists (SHA-256)')
    return True


def main():
    built, released = sys.argv[1:]
    os.makedirs(released, exist_ok=True)
    releases = list_releases()
    wanted = []
    for path in sorted(glob.glob('*/manifest.json')):
        with open(path, encoding='utf-8-sig') as f:
            manifest = json.load(f)
        digests = publish(manifest, archives_of(manifest), built, releases)
        wanted += [(f'{manifest["id"]}-v{manifest["version"]}', n, d) for n, d in digests.items()]
    with ThreadPoolExecutor(8) as pool:
        loaded = sum(pool.map(lambda w: fetch(*w, built, released), wanted))
    print(f'[+] {len(wanted)} published archives, {loaded} of them downloaded')


if __name__ == '__main__':
    main()
