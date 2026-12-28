#!/usr/bin/env python3
"""Which plugins does a change need built and tested? Job "changes" of ci.yml.

Usage: changed_plugins.py          prints the outputs of the job (NAME=value lines):
  plugins  "all", or the names of the plugins with a space between them, or nothing: only the checks
           that belong to no plugin (device templates, scripts)
  code     "false" when only Markdown files changed: nothing has to run
  build    "true" when there is a plugin to build
  rust     "true" when harmony-matter is one of them (it needs the Rust toolchain)
  groups   the host test machines, a JSON list 1 to n (scripts/host_groups.sh)

A file in a plugin's directory selects that plugin and the ones that use its files (lyrion includes
roon/stb_image.h). The lines of one plugin in build_plugins.sh and run_host_tests.sh select that plugin.
Everything else (common/, the rest of scripts/, .github/, a file this script does not know) selects all
of them, and so does every doubt: running too much is safe, skipping a test is not. The reasons go to
stderr. Run it in a checkout with the full history; test_changed_plugins.py tests it.
"""
import json
import math
import os
import re
import subprocess
import sys

MAX_GROUPS = 6
GROUP_SECONDS = 300  # one more machine for each of these
BUILD, TESTS, TIMES = 'build_plugins.sh', 'scripts/run_host_tests.sh', 'scripts/host_test_times.txt'
# Checked in every run of run_host_tests.sh, and part of no plugin. The times only balance the machines.
CHECKED_ALWAYS = re.compile(r'devices/|repository\.json(\.sig)?$|' + re.escape(TIMES) + '$')


class Everything(Exception):
    """The reason why every plugin is needed"""


def git(*args):
    run = subprocess.run(['git', *args], stdout=subprocess.PIPE, text=True)
    if run.returncode:
        raise Everything(f'git {" ".join(args)} failed')
    return run.stdout


def base_commit(env):
    """What the change is compared with. On main that is the last commit whose run succeeded, not the
    one before the push: its run may have failed or been replaced by this one."""
    event, ref = env.get('GITHUB_EVENT_NAME', ''), env.get('GITHUB_REF', '')
    if event == 'pull_request':
        # the checkout is the merge of the pull request: its first parent is the base branch
        if len(git('rev-list', '--parents', '-n', '1', 'HEAD').split()) != 3:
            raise Everything('the checkout is not the merge of the pull request')
        return git('rev-parse', 'HEAD^1').strip()
    if event == 'push' and ref == 'refs/heads/main':
        run = subprocess.run(['gh', 'run', 'list', '--repo', env['GITHUB_REPOSITORY'], '--workflow', 'ci.yml',
                              '--event', 'push', '--branch', 'main', '--status', 'success', '--limit', '1',
                              '--json', 'headSha', '--jq', '.[0].headSha // ""'], stdout=subprocess.PIPE, text=True)
        if run.returncode or not re.fullmatch(r'[0-9a-f]{40}', run.stdout.strip()):
            raise Everything('no earlier run on main that succeeded')
        return run.stdout.strip()
    raise Everything(f'event {event or "?"} on {ref or "?"}')


def split_build(text, plugins):
    """build_plugins.sh as ({plugin: its lines}, the other lines)"""
    own, rest = {}, []
    for line in text.replace('\\\n', ' ').split('\n'):
        call = re.match(r'build_c ([\w-]+) ', line)
        listed = re.match(r'for [pb] in (.*); do$', line)  # the lists to package and to check
        if call and call[1] in plugins:
            own.setdefault(call[1], []).append(line)
        elif listed:
            for name in listed[1].split():
                p = name.split('/')[0]
                if p in plugins:
                    own.setdefault(p, []).append(name)
                else:
                    rest.append(name)
        elif line.strip() and not line.lstrip().startswith('#'):
            rest.append(line)
    return own, rest


def split_tests(text, plugins):
    """run_host_tests.sh as ({plugin: its lines}, the other lines): its "if mine" blocks, its build_tv
    lines, and the NAME=(...) settings those use"""
    own, rest, settings = {}, [], {}
    lines = iter(text.replace('\\\n', ' ').split('\n'))
    for line in lines:
        block = re.match(r'if mine ([\w-]+)(:[\w-]+)?; then$', line)
        call = re.match(r'(?:PART=\S+ )?build_tv ([\w-]+) ', line)
        setting = re.match(r'([A-Z]+)=\(', line)
        end = 'fi' if block else None
        part = [line]
        if block or (setting and not line.endswith(')')):
            for more in lines:
                part.append(more)
                if more == end or (setting and more.endswith(')')):
                    break
                if more and not more[0].isspace():
                    raise Everything(f'{TESTS}: no end of "{line}"')
        name = (block or call or [None, None])[1]
        if name in plugins:
            own.setdefault(name, []).extend(part)
        elif setting:
            settings[setting[1]] = part
        else:
            rest += [p for p in part if p.strip() and not p.lstrip().startswith('#')]
    for name, part in settings.items():
        users = [p for p, used in own.items() if '${' + name + '[@]}' in '\n'.join(used)]
        for p in users:
            own[p] += part
        if not users:
            rest += part
    return own, rest


def changed_in(path, split, base, plugins):
    """The plugins whose lines of a shared script changed"""
    (old, old_rest), (new, new_rest) = (split(git('show', f'{c}:{path}'), plugins) for c in (base, 'HEAD'))
    if old_rest != new_rest:
        raise Everything(f'{path} changed outside the lines of a plugin')
    return {p for p in old.keys() | new.keys() if old.get(p) != new.get(p)}


def users_of(plugins, tests):
    """{plugin: the plugins that use its files}, from the paths in their sources and tests"""
    users = {p: set() for p in plugins}
    for p in plugins:
        text = '\n'.join(tests.get(p, []))
        for f in git('ls-files', '-z', '--', p).split('\0'):
            if f and not f.endswith('.md') and '/bin/' not in f:
                with open(f, encoding='utf-8', errors='replace') as source:
                    text += source.read()
        # "../roon/x.h", os.path.join(HERE, '..', 'samsung-tv'), "$ROOT/samsung-tv/test_net.h"
        for used in re.findall(r'''(?:\.\.|\$ROOT)(?:/|['"], *['"])([\w-]+)''', text):
            if used in users and used != p:
                users[used].add(p)
    return users


def select(base):
    """(the plugins that need a run, whether anything has to run)"""
    files = [f for f in git('diff', '--no-renames', '--name-only', '-z', base, 'HEAD').split('\0') if f]
    if not files:
        raise Everything(f'no changed files since {base}')
    files = [f for f in files if not f.endswith('.md')]
    # the template has no manifest: it is built and tested, and never released
    plugins = {f.split('/')[0] for f in git('ls-files', '-z', '--', '*/manifest.json').split('\0')
               if f.count('/') == 1} | {'template'}
    picked = set()
    for f in files:
        top = f.split('/')[0]
        if f == BUILD:
            picked |= changed_in(f, split_build, base, plugins)
        elif f == TESTS:
            picked |= changed_in(f, split_tests, base, plugins)
        elif '/' in f and top in plugins:
            picked.add(top)
        elif not CHECKED_ALWAYS.match(f):
            raise Everything(f'{f} changed')
    with open(TESTS, encoding='utf-8') as f:
        users = users_of(plugins, split_tests(f.read(), plugins)[0])
    todo = list(picked)
    while todo:
        more = users[todo.pop()] - picked
        picked |= more
        todo += more
    return picked, bool(files)


def group_count(picked):
    """Machines for the host tests: by their seconds, and never one without a test"""
    with open(TIMES, encoding='utf-8') as f:
        times = [line.split() for line in f if line.strip() and not line.startswith('#')]
    seconds = [int(s) for name, s in times if picked is None or re.split('[:/]', name)[0] in picked]
    return max(1, min(MAX_GROUPS, len(seconds), math.ceil(sum(seconds) / GROUP_SECONDS)))


def main():
    try:
        base = base_commit(os.environ)
        print(f'compared with {base}', file=sys.stderr)
        picked, code = select(base)
    except Everything as why:
        print(f'{why}: everything runs', file=sys.stderr)
        picked, code = None, True
    names = 'all' if picked is None else ' '.join(sorted(picked))
    print(f'plugins={names}')
    print(f'code={json.dumps(code)}')
    print(f'build={json.dumps(bool(names))}')
    print(f'rust={json.dumps(picked is None or "harmony-matter" in picked)}')
    print(f'groups={json.dumps(list(range(1, group_count(picked) + 1)))}')


if __name__ == '__main__':
    main()
