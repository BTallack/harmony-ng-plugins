#!/bin/bash
# Fuzz music-assistant with ASan and UBSan before each push to a PR (clang on macOS or Linux).
# Usage: BEARSSL_DIR=<BearSSL source tree> music-assistant/fuzz/run.sh [iterations per job, default 250000] [jobs, default 8]
# BearSSL is only linked (ws.h includes tls.h), never used: the plugin speaks plain ws://.
# A crash stops its job and leaves the input as <work>/crash-<seed>; rerun it with
#   <work>/fuzz <work>/seeds 0 <seed>   after copying the crash file into the seeds folder.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ITERS=${1:-250000}
JOBS=${2:-8}
: "${BEARSSL_DIR:?set BEARSSL_DIR to the BearSSL source tree}"
WORK=${WORK:-$(mktemp -d)}
mkdir -p "$WORK/seeds" "$WORK/bearssl"
python3 -I "$HERE/mkseeds.py" "$WORK/seeds"
(cd "$BEARSSL_DIR" && find src -name '*.c') | xargs -P 8 -I{} sh -c \
    'clang -O2 -I"$1/inc" -I"$1/src" -c "$1/{}" -o "$2/bearssl/$(echo {} | tr / _).o"' sh "$BEARSSL_DIR" "$WORK"
ar rcs "$WORK/libbearssl.a" "$WORK"/bearssl/*.o
clang -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wno-macro-redefined -D_GNU_SOURCE \
    -I"$BEARSSL_DIR/inc" -I"$HERE/../../common" -I"$HERE/.." "$HERE/fuzz.c" "$WORK/libbearssl.a" -o "$WORK/fuzz"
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
