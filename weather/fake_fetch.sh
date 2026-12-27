#!/bin/sh
# Stands in for the Hub's hub_fetch: same options, same exit codes, answers from curl.
out= max= t=
while [ $# -gt 1 ]; do case "$1" in -T) t=$2; shift 2;; --ca) shift 2;; --max) max=$2; shift 2;; -o) out=$2; shift 2;; *) exit 2;; esac; done
exec curl -sf --max-time "$t" --max-filesize "$max" -o "$out" "$1"
