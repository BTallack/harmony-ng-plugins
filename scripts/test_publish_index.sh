#!/bin/bash
# scripts/publish_index.sh against a scratch repository: run from run_host_tests.sh.
set -euo pipefail
S=$(cd "$(dirname "$0")" && pwd)
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
export HOME="$W" GIT_CONFIG_NOSYSTEM=1
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE
git config --global user.name t; git config --global user.email t@example.invalid
git config --global init.defaultBranch main; git config --global commit.gpgsign false
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; exit 1; }
echo "[*] publishing repository.json"
git init -q --bare "$W/hub.git"
git clone -q "$W/hub.git" "$W/dev" 2> /dev/null
cd "$W/dev"
mkdir scripts a
cp "$S/publish_index.sh" "$S/gen_repository.py" scripts/
manifest() { printf '{"id":"a","name":"A","version":"%s","author":"x","description":"d"}\n' "$1" > a/manifest.json; }
manifest 1.0.0; echo '{"plugins":[]}' > repository.json; echo old > repository.json.sig
git add -A; git commit -qm one; git push -q origin HEAD:main
mkdir "$W/rel"; echo archive > "$W/rel/a-plugin-v4-time64.tar.gz"
printf '#!/bin/sh\necho "signed $(sha256sum < "$2" | cut -c1-8)"\n' > "$W/sign"; chmod +x "$W/sign"
# as in CI: a shallow checkout of the commit that was built
build() { rm -rf "$W/ci"; git clone -q --depth 1 "file://$W/hub.git" "$W/ci"; }
publish() { bash "$W/ci/scripts/publish_index.sh" "$W/rel" "$@" > "$W/out" 2>&1 || { cat "$W/out"; bad "publish_index.sh failed"; }; }
main() { git --git-dir="$W/hub.git" "$@"; }
listed() { main show main:repository.json | python3 -c 'import json,sys; print(json.load(sys.stdin)["plugins"][0]["version"])'; }

build
# main moves on after the checkout, with a file of its own and another repository.json: this was a
# conflict that stopped the release
echo more > notes.txt; echo '{"plugins":[{"id":"gone","version":"9"}]}' > repository.json
git add -A; git commit -qm two; git push -q origin HEAD:main
publish "$W/sign"
[ "$(listed)" = 1.0.0 ] && [ "$(main show main:notes.txt)" = more ] && ok "on top of a main that moved, its files kept" || bad "main moved: $(cat "$W/out")"
[ "$(main show main:repository.json.sig)" = "signed $(main show main:repository.json | sha256sum | cut -c1-8)" ] && ok "signed as published" || bad "signature"
[ "$(main log -1 --format='%an %s' main)" = "github-actions[bot] chore(repo): update repository.json from releases [skip ci]" ] && ok "the commit of the bot" || bad "commit"
[ "$(main diff --name-only main~1 main | paste -sd' ' -)" = "repository.json repository.json.sig" ] && ok "only these two files" || bad "other files"

before=$(main rev-parse main); build; publish "$W/sign"
[ "$(main rev-parse main)" = "$before" ] && grep -q unchanged "$W/out" && ok "nothing new: no commit" || bad "a commit without a change"

# main moves between the fetch and the push
git pull -q origin main 2> /dev/null; manifest 1.1.0; git add -A; git commit -qm three; git push -q origin HEAD:main; build
cat > "$W/hub.git/hooks/update" <<H
#!/bin/sh
[ -e "$W/moved" ] && exit 0
touch "$W/moved"; exit 1
H
chmod +x "$W/hub.git/hooks/update"
publish "$W/sign"
[ "$(listed)" = 1.1.0 ] && grep -q "try 1" "$W/out" && ok "refused once: tried again" || bad "refused once: $(cat "$W/out")"

git pull -q origin main 2> /dev/null; manifest 1.2.0; git add -A; git commit -qm four; git push -q origin HEAD:main; build
printf '#!/bin/sh\nexit 1\n' > "$W/hub.git/hooks/update"
if bash "$W/ci/scripts/publish_index.sh" "$W/rel" "$W/sign" > "$W/out" 2>&1; then bad "never taken, but reported as done"; else ok "never taken: an error"; fi
printf '#!/bin/sh\nexit 1\n' > "$W/nosign"; chmod +x "$W/nosign"; rm "$W/hub.git/hooks/update"; before=$(main rev-parse main)
if bash "$W/ci/scripts/publish_index.sh" "$W/rel" "$W/nosign" > "$W/out" 2>&1 || [ "$(main rev-parse main)" != "$before" ]; then bad "pushed without the signature"; else ok "signing fails: nothing pushed"; fi
if bash "$W/ci/scripts/publish_index.sh" "$W/rel" > "$W/out" 2>&1 || [ "$(main rev-parse main)" != "$before" ]; then bad "pushed without a sign program"; else ok "no sign program: nothing pushed"; fi
