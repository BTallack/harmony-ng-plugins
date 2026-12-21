#!/bin/bash
# Fuzz sonos-upnp with ASan and UBSan before each push to a PR (clang on macOS or Linux).
# Usage: sonos-upnp/fuzz/run.sh [iterations per job, default 250000] [jobs, default 8]
# A crash stops its job and leaves the input as <work>/crash-<seed>; rerun it with
#   <work>/fuzz <work>/seeds 0 <seed>   after copying the crash file into the seeds folder.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ITERS=${1:-250000}
JOBS=${2:-8}
WORK=${WORK:-$(mktemp -d)}
mkdir -p "$WORK/seeds"
python3 -I "$HERE/mkseeds.py" "$WORK/seeds"
clang -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wno-macro-redefined \
    -I"$HERE/../../common" -I"$HERE/.." "$HERE/fuzz.c" -o "$WORK/fuzz"
for i in $(seq 1 "$JOBS"); do
    ("$WORK/fuzz" "$WORK/seeds" "$ITERS" $((i * 7919)) "$WORK" > "$WORK/run$i.log" 2>&1; echo "exit $?" >> "$WORK/run$i.log") &
done
wait
fail=0
for i in $(seq 1 "$JOBS"); do
    if grep -q "^exit 0" "$WORK/run$i.log"; then echo "job $i: $(grep '^ok' "$WORK/run$i.log")"
    else echo "job $i FAILED:"; grep -m3 -E "runtime error|ERROR: AddressSanitizer|SUMMARY" "$WORK/run$i.log" || tail -5 "$WORK/run$i.log"; fail=1; fi
done
if [ "$fail" = 0 ]; then rm -rf "$WORK"; echo "all $JOBS jobs clean"; else echo "kept $WORK"; exit 1; fi
