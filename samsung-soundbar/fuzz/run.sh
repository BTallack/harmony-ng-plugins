#!/bin/bash
# Fuzz samsung-soundbar with ASan and UBSan (clang on macOS or Linux). Development branch only.
# Usage: BEARSSL_DIR=... samsung-soundbar/fuzz/run.sh [cases per job, default 250000] [jobs, default 8]
# A crash stops its job and prints the case's state; <work>/fuzz 1 x<state> runs that case again.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
: "${BEARSSL_DIR:?set BEARSSL_DIR to the BearSSL source tree}"
CASES=${1:-250000}
JOBS=${2:-8}
WORK=${WORK:-$(mktemp -d)}
SRC=${SRC:-$HERE/..}   # another copy of the plugin, to check that a planted bug is found
if [ ! -f "$WORK/libbearssl.a" ]; then
    mkdir -p "$WORK/o"
    (cd "$BEARSSL_DIR" && find src -name '*.c' | xargs -P 8 -I{} sh -c \
        'clang -O2 -g -fsanitize=address -Iinc -Isrc -c "$1" -o "$2/o/$(echo "$1" | tr / _).o"' _ {} "$WORK")
    ar rcs "$WORK/libbearssl.a" "$WORK"/o/*.o
    rm -rf "$WORK/o"
fi
clang -O1 -g -Wall -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=undefined ${EXTRA:-} \
    -I"$SRC" -I"$HERE/../../common" -I"$BEARSSL_DIR/inc" "$HERE/fuzz.c" "$WORK/libbearssl.a" -o "$WORK/fuzz"
for i in $(seq 1 "$JOBS"); do
    ("$WORK/fuzz" "$CASES" $((i * 7919)) > "$WORK/run$i.log" 2>&1 && echo "exit 0" >> "$WORK/run$i.log" || true) &
done
wait
fail=0
for i in $(seq 1 "$JOBS"); do
    if grep -q "^exit 0" "$WORK/run$i.log"; then echo "job $i: $(grep '^ok' "$WORK/run$i.log")"
    else echo "job $i FAILED:"; grep -m4 -E "ERROR|runtime error|SUMMARY|case state" "$WORK/run$i.log" || tail -5 "$WORK/run$i.log"; fail=1; fi
done
[ "$fail" = 0 ] && echo "all $JOBS jobs clean" || { echo "kept $WORK"; exit 1; }
