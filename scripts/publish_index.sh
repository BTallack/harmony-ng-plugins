#!/bin/bash
# Writes repository.json from the published archives and pushes it to main (release.yml).
#
#   scripts/publish_index.sh <archives dir> <sign program>
#
# The manifests are the ones of this checkout, the commit the archives were built from. The rest comes
# from main as it is now: gen_repository.py keeps older releases from its repository.json, and the new
# commit goes on top of it, so a push that came meanwhile is no conflict. When main moves between the
# two, it starts again. <sign program> sign <file> prints the signature (repository.json.sig).
set -euo pipefail
usage="usage: publish_index.sh <archives dir> <sign program>"
released=$(cd "${1:?$usage}" && pwd)
sign=${2:?$usage}
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export GIT_AUTHOR_NAME="github-actions[bot]" GIT_AUTHOR_EMAIL="41898282+github-actions[bot]@users.noreply.github.com"
export GIT_COMMITTER_NAME="$GIT_AUTHOR_NAME" GIT_COMMITTER_EMAIL="$GIT_AUTHOR_EMAIL"

for try in 1 2 3 4 5; do
    git fetch -q --depth=1 origin main
    main=$(git rev-parse FETCH_HEAD)
    git show "$main:repository.json" > repository.json
    python3 scripts/gen_repository.py . "$released"
    # a commit on top of main without a checkout of it: this tree stays the one that was built
    export GIT_INDEX_FILE="$tmp/index"
    git read-tree "$main"
    git update-index --add --cacheinfo "100644,$(git hash-object -w repository.json),repository.json"
    "$sign" sign repository.json > "$tmp/sig"
    git update-index --add --cacheinfo "100644,$(git hash-object -w "$tmp/sig"),repository.json.sig"
    tree=$(git write-tree)
    unset GIT_INDEX_FILE
    if [ "$tree" = "$(git rev-parse "$main^{tree}")" ]; then
        echo "repository.json unchanged"
        exit 0
    fi
    commit=$(git commit-tree "$tree" -p "$main" -m "chore(repo): update repository.json from releases [skip ci]")
    if git push -q origin "$commit:refs/heads/main"; then
        echo "repository.json updated: $commit"
        exit 0
    fi
    echo "[*] main did not take it (try $try): once more from its newest commit"
done
echo "[!] repository.json was not pushed" >&2
exit 1
