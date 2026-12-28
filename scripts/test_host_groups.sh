#!/bin/bash
# scripts/host_groups.sh and the CI matrix: every host test runs on exactly one machine. Run from
# run_host_tests.sh, so in every group: a matrix that leaves a group out must not also leave this out.
set -u
unset PLUGINS # of run_host_tests.sh: here it is about all of them
ROOT=$(cd "$(dirname "$0")/.." && pwd)
S="$ROOT/scripts"
fail=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
echo "[*] groups of the host tests"

# the tests of run_host_tests.sh: "if mine <name>;" and the build_tv lines
tests=$(awk '
    /^if mine [^ ]+; then$/ { sub(/;$/, "", $3); print $3 }
    /^(PART=[^ ]+ )?build_tv [^ ]/ { p = ""; i = 1; if ($1 ~ /^PART=/) { p = ":" substr($1, 6); i = 2 } print $(i + 1) "/" $(i + 3) p }
' "$S/run_host_tests.sh")
calls=$(grep -v '^ *#' "$S/run_host_tests.sh" | grep -cE '(^|[ ;&|(])(build_tv|mine) [a-z]')
[ -n "$tests" ] && [ "$(wc -l <<< "$tests")" = "$calls" ] && ok "$calls tests" || bad "$(wc -l <<< "$tests") tests found, $calls lines call build_tv or mine: write them at the start of a line"
grep -qx harmony-matter <<< "$tests" && ok "harmony-matter is a test (HOST_GROUP=rust)" || bad "harmony-matter is missing"

listed=$(grep -v '^#' "$S/host_test_times.txt" | grep -v '^[[:space:]]*$')
awk 'NF != 2 || $2 !~ /^[1-9][0-9]*$/ { bad = 1 } END { exit bad || !NR }' <<< "$listed" && ok "times: a name and whole seconds per line" || bad "host_test_times.txt: a line is not <test> <seconds>"
dups=$(awk '{ print $1 }' <<< "$listed" | sort | uniq -d)
[ -z "$dups" ] && ok "times: no test twice" || bad "host_test_times.txt: twice: $dups"
stale=$(awk '{ print $1 }' <<< "$listed" | grep -vxF "$tests")
[ -z "$stale" ] && ok "times: every name is a test" || bad "host_test_times.txt: no such test in run_host_tests.sh: $stale"

# ci.yml: the matrix is the list of changed_plugins.py (1 to n), each machine runs its own group of as
# many as there are machines, and one job runs "rust"
ci="$ROOT/.github/workflows/ci.yml"
count=6
want=$(seq -s, 1 "$count")
# shellcheck disable=SC2016 # GitHub's ${{ }}, matched as text
{
    matrix=$(grep -c '^ *group: *\${{ *fromJSON(needs\.changes\.outputs\.groups) *}} *$' "$ci")
    total=$(grep -c '^ *HOST_GROUPS: *\${{ *strategy\.job-total *}} *$' "$ci")
    own=$(grep -c '^ *HOST_GROUP: *\${{ *matrix\.group *}} *$' "$ci"); rust=$(grep -c '^ *HOST_GROUP: *rust *$' "$ci"); any=$(grep -c '^ *HOST_GROUP:' "$ci")
}
[ "$matrix" = 1 ] && [ "$total" = 1 ] && ok "ci.yml: the matrix has every group" || bad "ci.yml: the matrix and HOST_GROUPS do not come from changed_plugins.py"
[ "$own" = 1 ] && [ "$rust" = 1 ] && [ "$any" = 2 ] && ok "ci.yml: each group once, and harmony-matter" || bad "ci.yml: HOST_GROUP: $own of the matrix, $rust rust, $any in all"

# the groups of the real tests: each a number of the matrix, and no group is empty
used=$(while read -r t; do [ "$t" = harmony-matter ] || sh "$S/host_groups.sh" "$count" "$t" || echo "none:$t"; done <<< "$tests" | sort -u | paste -sd, -)
[ "$used" = "$want" ] && ok "every test is in one of the $count groups, no group is empty" || bad "the tests are in the groups $used"

# the dealing itself, with times of its own
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
cp "$S/host_groups.sh" "$work/"
printf '%s\n' "# comment" "b 70" "a 100" "" "d 50" "c 50" > "$work/host_test_times.txt"
# two groups: a -> 1 (100), b -> 2 (70), c -> 2 (120), d -> 1 (150); one without a time -> 2
got=$(for t in a b c d new; do sh "$work/host_groups.sh" 2 "$t"; done | paste -sd' ' -)
[ "$got" = "1 2 2 1 2" ] && ok "longest first, to the group with the least" || bad "dealt '$got'"
# only plugin b and c: the others take no time -> 1 (70), 2 (50)
got=$(for t in b c; do PLUGINS="b c" sh "$work/host_groups.sh" 2 "$t"; done | paste -sd' ' -)
[ "$got" = "1 2" ] && ok "PLUGINS: only the tests of these" || bad "PLUGINS: dealt '$got'"
for args in "" "2" "0 a" "x a" "2 0 check" "2 3 check" "2 x check"; do
    # shellcheck disable=SC2086
    if sh "$work/host_groups.sh" $args > /dev/null 2>&1; then bad "host_groups.sh $args accepted"; else ok "host_groups.sh '$args' refused"; fi
done
exit "$fail"
