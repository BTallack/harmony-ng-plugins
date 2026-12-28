#!/usr/bin/env python3
"""scripts/changed_plugins.py in a small repository, and with the real scripts: run from
run_host_tests.sh."""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import changed_plugins as cp  # noqa: E402

ENV = {k: v for k, v in os.environ.items() if not k.startswith(('GIT_', 'GITHUB_'))}
ENV.update({f'GIT_{who}_{what}': 'test@example.invalid' for who in ('AUTHOR', 'COMMITTER') for what in ('NAME', 'EMAIL')})
BUILD = '''build_c() {
    :
}
build_c tv tv.c tv
build_c bar bar.c bar
for b in tv/bin/tv bar/bin/bar \\
         other; do
    :
done
for p in tv bar $ONLY_SOME; do
    :
done
'''
TESTS = '''mine() {
    :
}
if mine bar; then
    echo bar
fi
TV=(-DA=1
    -DB=2)
PART=keys build_tv tv tv.c test_tv.py "${TV[@]}"
build_tv tv tv.c test_more.py -DC=1 \\
    -DD=1
'''
TIMES = '# seconds\ntv/test_tv.py:keys 400\ntv/test_more.py 300\nbar 20\n'
FILES = {'build_plugins.sh': BUILD, 'scripts/run_host_tests.sh': TESTS, 'scripts/host_test_times.txt': TIMES,
         'tv/manifest.json': '{}', 'tv/tv.c': 'x\n', 'tv/README.md': 'x\n', 'bar/manifest.json': '{}',
         'bar/bar.c': '#include "../tv/tv.h"\n', 'harmony-matter/manifest.json': '{}', 'template/my_plugin.c': 'x\n',
         'devices/tv.json': '{}', 'common/plugin.h': 'x\n', 'repository.json': '{}'}
fail = 0


def ok(what, got, want):
    global fail
    good = got == want
    fail |= not good
    print(f'  {"ok  " if good else "FAIL"} {what}' + ('' if good else f': {got}, not {want}'))


def git(d, *args):
    return subprocess.run(['git', '-c', 'commit.gpgsign=false', *args], cwd=d, env=ENV, check=True, stdout=subprocess.PIPE, text=True).stdout.strip()


def write(d, files):
    for name, text in files.items():
        path = os.path.join(d, name)
        if text is None:
            os.remove(path)
            continue
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'w', encoding='utf-8') as f:
            f.write(text)
    git(d, 'add', '-A')
    git(d, 'commit', '-q', '--allow-empty', '-m', 'x')


def change(files, event='pull_request', ref='refs/pull/1/merge', gh=None):
    """The outputs for a pull request (or a push to main) with these files"""
    with tempfile.TemporaryDirectory() as d:
        git(d, 'init', '-q', '-b', 'main')
        write(d, FILES)
        base = git(d, 'rev-parse', 'HEAD')
        git(d, 'checkout', '-q', '-b', 'change')
        write(d, files)
        if event == 'pull_request':
            # main went on meanwhile: not part of the change
            git(d, 'checkout', '-q', 'main')
            write(d, {'common/plugin.h': 'newer\n'})
            git(d, 'merge', '-q', '--no-ff', '-m', 'merge', 'change')
        os.mkdir(f'{d}/.git/bin')
        with open(f'{d}/.git/bin/gh', 'w', encoding='utf-8') as f:
            f.write(f'#!/bin/sh\n{gh or "echo " + base}\n')
        os.chmod(f'{d}/.git/bin/gh', 0o755)
        r = subprocess.run([sys.executable, os.path.join(HERE, 'changed_plugins.py')], cwd=d, check=True, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                           env={**ENV, 'PATH': f'{d}/.git/bin:{ENV["PATH"]}', 'GITHUB_REPOSITORY': 'o/r',
                                'GITHUB_EVENT_NAME': event, 'GITHUB_REF': ref})
        return dict(line.split('=', 1) for line in r.stdout.splitlines())


def plugins(what, files, want, **how):
    ok(what, change(files, **how)['plugins'], want)


ok('one plugin', change({'bar/bar.c': 'y\n'}), {'plugins': 'bar', 'code': 'true', 'build': 'true', 'rust': 'false', 'groups': '[1]'})
ok('and the one that uses its files', change({'tv/tv.c': 'y\n'}),
   {'plugins': 'bar tv', 'code': 'true', 'build': 'true', 'rust': 'false', 'groups': '[1, 2, 3]'})
ok('two plugins, one in Rust', change({'bar/bar.c': 'y\n', 'harmony-matter/src/main.rs': 'y\n'}),
   {'plugins': 'bar harmony-matter', 'code': 'true', 'build': 'true', 'rust': 'true', 'groups': '[1]'})
ok('only Markdown', change({'tv/README.md': 'y\n', 'README.md': 'y\n'}),
   {'plugins': '', 'code': 'false', 'build': 'false', 'rust': 'false', 'groups': '[1]'})
ok('only a device template', change({'devices/tv.json': '{"a": 1}'}),
   {'plugins': '', 'code': 'true', 'build': 'false', 'rust': 'false', 'groups': '[1]'})
ok('common/', change({'common/plugin.h': 'y\n', 'bar/bar.c': 'y\n'}, event='push', ref='refs/heads/main'),
   {'plugins': 'all', 'code': 'true', 'build': 'true', 'rust': 'true', 'groups': '[1, 2, 3]'})
plugins('Markdown and repository.json next to a plugin', {'bar/bar.c': 'y\n', 'README.md': 'y\n', 'repository.json': '[]'}, 'bar')
plugins('the template', {'template/my_plugin.c': 'y\n'}, 'template')
plugins('the workflow', {'.github/workflows/ci.yml': 'y\n'}, 'all')
plugins('a shared script', {'scripts/fake_ws.py': 'y\n'}, 'all')
plugins('an unknown file', {'new.txt': 'y\n'}, 'all')
plugins('a plugin that is gone', {'bar/manifest.json': None, 'bar/bar.c': None}, 'all')
plugins('a file moved from one plugin to another', {'bar/bar.c': None, 'harmony-matter/bar.c': FILES['bar/bar.c']}, 'bar harmony-matter')
plugins('a new plugin with its lines in the scripts',
        {'new/manifest.json': '{}', 'new/new.c': 'x\n', 'scripts/host_test_times.txt': TIMES + 'new 9\n',
         'build_plugins.sh': BUILD.replace('build_c bar', '# new\nbuild_c new new.c new\nbuild_c bar').replace(' other', ' new/bin/new other')
         .replace('tv bar $', 'tv bar new $'),
         'scripts/run_host_tests.sh': TESTS + 'NEW=(-DX=1)\nbuild_tv new new.c test_new.py "${NEW[@]}"\nif mine new:check; then\n    echo\nfi\n'}, 'new')
plugins('the build line of a plugin', {'build_plugins.sh': BUILD.replace('bar.c bar', 'bar.c bar -lm')}, 'bar')
plugins('the other lines of the build', {'build_plugins.sh': BUILD.replace('    :\n}', '    true\n}')}, 'all')
plugins('the test block of a plugin', {'scripts/run_host_tests.sh': TESTS.replace('echo bar', 'echo more')}, 'bar')
plugins('the second line of a test', {'scripts/run_host_tests.sh': TESTS.replace('-DD=1', '-DD=2')}, 'bar tv')
plugins('the settings of a test', {'scripts/run_host_tests.sh': TESTS.replace('-DB=2', '-DB=3')}, 'bar tv')
plugins('the other lines of the tests', {'scripts/run_host_tests.sh': TESTS.replace('    :\n}', '    true\n}')}, 'all')
plugins('settings without an end', {'scripts/run_host_tests.sh': TESTS.replace('-DB=2)', '-DB=2) # x')}, 'all')
main = {'event': 'push', 'ref': 'refs/heads/main'}
plugins('a push to main: since the last good run', {'bar/bar.c': 'y\n'}, 'bar', **main)
plugins('main without a good run', {'bar/bar.c': 'y\n'}, 'all', gh='echo', **main)
plugins('main when gh fails', {'bar/bar.c': 'y\n'}, 'all', gh='exit 1', **main)
plugins('main when the commit is not there', {'bar/bar.c': 'y\n'}, 'all', gh='echo ' + 'a' * 40, **main)
plugins('nothing changed', {}, 'all', **main)
plugins('by hand', {'bar/bar.c': 'y\n'}, 'all', event='workflow_dispatch', ref='refs/heads/main')

# The real scripts: their lines are found, and no machine is without a test whatever is selected
os.chdir(os.path.join(HERE, '..'))
real = {f.split('/')[0] for f in cp.git('ls-files', '--', '*/manifest.json').split() if f.count('/') == 1} | {'template'}
with open(cp.TESTS, encoding='utf-8') as f:
    tests, rest = cp.split_tests(f.read(), real)
ok('run_host_tests.sh: every test belongs to a plugin', [r for r in rest if r.startswith(('build_tv ', 'PART=', 'if mine'))], [])
with open(cp.BUILD, encoding='utf-8') as f:
    built = cp.split_build(f.read(), real)[0]
ok('build_plugins.sh: the plugins are found', {'wol', 'xbox', 'lyrion'} <= built.keys(), True)
users = cp.users_of(real, tests)
ok('lyrion uses files of roon', 'lyrion' in users['roon'], True)
ok('samsung-soundbar uses files of samsung-tv', 'samsung-soundbar' in users['samsung-tv'], True)
with open(cp.TIMES, encoding='utf-8') as f:
    timed = [line.split()[0] for line in f if line.strip() and not line.startswith('#')]
empty = []
for p in [None, *sorted(real)]:
    n = cp.group_count(None if p is None else {p})
    mine = [t for t in timed if p in (None, t.replace(':', '/').split('/')[0])]
    env = {**os.environ, 'PLUGINS': p or 'all'}
    used = {subprocess.check_output(['sh', 'scripts/host_groups.sh', str(n), t], env=env, text=True).strip() for t in mine}
    if mine and used != {str(g) for g in range(1, n + 1)}:
        empty.append((p, n, used))
ok('every machine has a test', empty, [])
sys.exit(fail)
