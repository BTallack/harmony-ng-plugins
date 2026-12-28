#!/usr/bin/env python3
"""scripts/publish_releases.py with a fake gh and a fake curl: run from run_host_tests.sh."""
import hashlib
import json
import os
import subprocess
import sys
import tempfile

SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'publish_releases.py')
ALL = ['-plugin-v4-time64', '-plugin-linux-arm64', '-plugin-linux-armhf', '-plugin-linux-x86_64']
# keeps its releases in state.json: {tag: {archive: text}}; "fail" lists what the next calls do (curl
# runs several times at once: it writes only its line in calls, and "fail" holds for each of them)
FAKE = r'''#!/usr/bin/env python3
import hashlib, json, os, sys
state = json.load(open("state.json")); a = sys.argv[1:]; me = os.path.basename(sys.argv[0])
def save(): json.dump(state, open("state.json", "w"))
kind = me if me == "curl" else a[0] if a[0] == "api" else a[1]
open("calls", "a").write(json.dumps([kind] + a) + "\n")
fail = state["fail"].get(kind) or [""]; how = fail.pop(0)
if kind != "curl": save()
if how == "503": sys.exit("HTTP 503")
rel = state["releases"]
if kind == "api":
    for tag, files in rel.items():
        print(json.dumps({"tag": tag, "assets": [{"name": n, "digest": "sha256:" + hashlib.sha256(t.encode()).hexdigest()} for n, t in files.items()]}))
elif kind == "curl":
    tag, name = a[-1].split("/")[-2:]
    open(a[a.index("-o") + 1], "w").write("broken" if how == "broken" else rel[tag][name])
else:
    tag = a[2]; files = [f for f in a[3:] if f.endswith(".tar.gz")]
    if kind == "create" and tag in rel: sys.exit("already exists")
    for f in files[:1] if how == "half" else files:
        name = os.path.basename(f)
        if name in rel.get(tag, {}): sys.exit("a published archive replaced")
        rel.setdefault(tag, {})[name] = open(f).read()
    save()
    if how in ("half", "late"): sys.exit("HTTP 502")
'''


def ok(what, good, more=''):
    print(f'  {"ok  " if good else "FAIL"} {what}')
    if not good:
        sys.exit(str(more))


def run(manifests, releases=None, fail=None, build='new', unbuilt=()):
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(f'{d}/bin')
        os.makedirs(f'{d}/dist')
        for tool in ('gh', 'curl'):
            with open(f'{d}/bin/{tool}', 'w') as f:
                f.write(FAKE)
            os.chmod(f'{d}/bin/{tool}', 0o755)
        for m in manifests:
            os.makedirs(f'{d}/{m["id"]}')
            with open(f'{d}/{m["id"]}/manifest.json', 'w') as f:
                json.dump(m, f)
            for a in [] if m['id'] in unbuilt else [*ALL, '-plugin']:
                with open(f'{d}/dist/{m["id"]}{a}.tar.gz', 'w') as f:
                    f.write(f'{build} {m["id"]}{a}')
        with open(f'{d}/state.json', 'w') as f:
            json.dump({'releases': releases or {}, 'fail': fail or {}}, f)
        r = subprocess.run([sys.executable, SCRIPT, 'dist', 'released'], cwd=d, capture_output=True, text=True,
                           env={**os.environ, 'PATH': f'{d}/bin:{os.environ["PATH"]}', 'PUBLISH_WAITS': '0 0',
                                'GITHUB_REPOSITORY': 'o/r', 'GITHUB_SHA': 'abc'})
        with open(f'{d}/state.json') as f:
            state = json.load(f)
        with open(f'{d}/calls') as f:
            calls = [json.loads(line) for line in f]
        got = {}
        for n in sorted(os.listdir(f'{d}/released')) if os.path.isdir(f'{d}/released') else []:
            with open(f'{d}/released/{n}') as f:
                got[n] = f.read()
        return r, state['releases'], got, calls


def count(calls, kind):
    return sum(c[0] == kind for c in calls)


def files(pid, text, names=ALL):
    return {f'{pid}{a}.tar.gz': f'{text} {pid}{a}' for a in names}


A = {'id': 'a', 'version': '1.0.0'}
B = {'id': 'b', 'version': '2.0.0'}
print('[*] publishing releases')
r, rel, got, calls = run([A, B], {'b-v2.0.0': files('b', 'new')})
ok('a new version is released, with every archive', rel['a-v1.0.0'] == files('a', 'new'), r)
notes = next(c for c in calls if c[0] == 'create')[-1]
ok('its notes name the SHA-256 and the commit', all(hashlib.sha256(t.encode()).hexdigest() in notes
   for t in files('a', 'new').values()) and 'Built from abc.' in notes, notes)
ok('one request for the list, no download of what is the same',
   (count(calls, 'api'), count(calls, 'create'), count(calls, 'curl')) == (1, 1, 0), calls)
ok('the archives of both for repository.json', got == {**files('a', 'new'), **files('b', 'new')}, got)

old = {'a-v1.0.0': files('a', 'old')}
r, rel, got, calls = run([A], old)
ok('a released version stays: its own archives, not the ones of this build',
   r.returncode == 0 and rel == old and got == files('a', 'old') and count(calls, 'curl') == 4, r)
r, rel, got, calls = run([A], {'a-v1.0.0': files('a', 'old', ALL[:2])})
want = {**files('a', 'old', ALL[:2]), **files('a', 'new', ALL[2:])}
ok('missing platforms are added, the others stay', r.returncode == 0 and rel['a-v1.0.0'] == want == got, r)
r, rel, got, calls = run([{**A, 'platform': 'any'}, {**B, 'platforms': ['linux-arm64', 'linux-armhf']}])
ok('only the archives of its platforms', rel == {'a-v1.0.0': files('a', 'new', ['-plugin']),
                                                 'b-v2.0.0': files('b', 'new', ALL[1:3])}, r)

r, rel, got, calls = run([A, B], {**old, 'b-v1.0.0': {}}, unbuilt=('a',))
ok('a plugin this run did not build: its published archives', r.returncode == 0 and got == {**files('a', 'old'), **files('b', 'new')}, r)
r, rel, got, calls = run([A], unbuilt=('a',))
ok('not built and not published: an error that says what to do', r.returncode != 0 and 'by hand' in r.stderr and not rel, r)

r, rel, got, calls = run([A], fail={'api': ['503'], 'create': ['503']})
ok('HTTP 503: tried again', r.returncode == 0 and got == files('a', 'new'), r)
r, rel, got, calls = run([A], fail={'create': ['half']})
ok('broke off in the middle: the rest is added', r.returncode == 0 and rel['a-v1.0.0'] == files('a', 'new') == got, r)
r, rel, got, calls = run([A], fail={'create': ['late']})
ok('published, but reported as failed: not again', r.returncode == 0 and count(calls, 'create') == 1, r)
r, rel, got, calls = run([A], fail={'create': ['503'] * 3})
ok('never taken: an error', r.returncode != 0 and not got, r)
r, rel, got, calls = run([A], fail={'api': ['503'] * 3})
ok('no list: an error, nothing released', r.returncode != 0 and not rel, r)
r, rel, got, calls = run([A], old, fail={'curl': ['broken']})
ok('a download with another SHA-256: an error', r.returncode != 0 and 'SHA-256' in r.stderr, r)
r, rel, got, calls = run([A], old, fail={'curl': ['503']})
ok('a download that fails: an error', r.returncode != 0, r)
