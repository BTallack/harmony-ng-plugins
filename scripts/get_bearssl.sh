#!/bin/sh
# The BearSSL sources of the commit that ci.yml pins: get_bearssl.sh <dir>, with BEARSSL_GIT and
# BEARSSL_COMMIT. Tries again when the server does not answer.
set -eu
dir=${1:?usage: get_bearssl.sh <dir>}
for wait in 5 15 45 last; do
    rm -rf "$dir"
    if git clone -q "$BEARSSL_GIT" "$dir"; then
        git -C "$dir" checkout -q --detach "$BEARSSL_COMMIT"
        exit 0
    fi
    [ "$wait" = last ] || sleep "$wait"
done
echo "[!] BearSSL cannot be fetched from $BEARSSL_GIT" >&2
exit 1
