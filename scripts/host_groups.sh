#!/bin/sh
# Which CI machine runs a host test (scripts/run_host_tests.sh).
#
#   scripts/host_groups.sh <groups> <test>            prints its group, 1 to <groups>
#   scripts/host_groups.sh <groups> <group> check     fails when <group> is not one of them
#
# The tests are dealt by their times in scripts/host_test_times.txt: longest first, each to the group
# with the least seconds so far (the first such group on a tie), so the groups end about the same
# length. A test without a time goes to the group that has the least at the end. The same name, file
# and count always give the same group, so every test runs on exactly one machine and the machines
# need not talk to each other. With PLUGINS="<plugin> ..." only the tests of these are dealt.
set -eu
groups=${1:-}
name=${2:-}
case "$groups" in ''|*[!0-9]*|0*) echo "host_groups.sh: <groups> must be a number from 1, not '$groups'" >&2; exit 2 ;; esac
[ -n "$name" ] || { echo "usage: host_groups.sh <groups> <test>" >&2; exit 2; }
if [ "${3:-}" = check ]; then
    case "$name" in *[!0-9]*|0*) echo "host_groups.sh: <group> must be a number from 1, not '$name'" >&2; exit 2 ;; esac
    [ "$name" -le "$groups" ] || { echo "host_groups.sh: group $name of $groups" >&2; exit 2; }
    exit 0
fi
times="$(cd "$(dirname "$0")" && pwd)/host_test_times.txt"
# longest first, then by name
sorted=$(grep -v '^#' "$times" | grep -v '^[[:space:]]*$' | LC_ALL=C sort -k2,2nr -k1,1)
printf '%s\n' "$sorted" | LC_ALL=C awk -v groups="$groups" -v name="$name" -v plugins=" ${PLUGINS-all} " '
    function least(  g, best) { best = 1; for (g = 2; g <= groups; g++) if (load[g] < load[best]) best = g; return best }
    BEGIN { for (g = 1; g <= groups; g++) load[g] = 0 }
    { p = $1; sub(/[:\/].*/, "", p); if (plugins != " all " && !index(plugins, " " p " ")) next }
    { g = least(); load[g] += $2; if ($1 == name) found = g }
    END { print found ? found : least() }'
