#!/bin/sh
# Builds harmony-matter, a static Rust program, for one platform (build_plugins.sh calls it).
#   PLATFORM=v4 MATTER_TOOLCHAIN_BIN=<musl toolchain>/bin sh harmony-matter/build.sh <out file>
# v4 and v4-time64 get the same binary: it uses no library of the Hub. It needs Bootlin's
# mips32--musl--stable-2025.08-1 as the linker, and the nightly below, because Rust has no
# prebuilt standard library for the Hub's CPU. The linux-* platforms need only stable Rust with
# the platform's musl target (rustup target add).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$1
NIGHTLY="${MATTER_NIGHTLY:-nightly-2026-12-01}"
export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$here/../build/harmony-matter}"
cd "$here"
case "$PLATFORM" in
    v4|v4-time64)
        PATH="$MATTER_TOOLCHAIN_BIN:$PATH"; export PATH
        # A static Rust program links -lunwind: with GCC that library is libgcc_eh
        mkdir -p "$CARGO_TARGET_DIR/lib"
        ln -sf "$(mips-buildroot-linux-musl-gcc -print-file-name=libgcc_eh.a)" "$CARGO_TARGET_DIR/lib/libunwind.a"
        # No unwind tables: a panic aborts, and they are a tenth of the archive
        export RUSTFLAGS="-Cforce-unwind-tables=no -Lnative=$CARGO_TARGET_DIR/lib --remap-path-prefix=$HOME=/home"
        # The target is a file because Rust's own mips-unknown-linux-musl is soft-float: this
        # toolchain's C library uses the hard-float ABI (the kernel emulates the missing FPU)
        cargo "+$NIGHTLY" build --locked --profile hub --target mips/mips-hub-linux-musl.json \
            -Zbuild-std=std,panic_abort -Zbuild-std-features=optimize_for_size -Zjson-target-spec
        t=mips-hub-linux-musl ;;
    linux-arm64) t=aarch64-unknown-linux-musl ;;
    linux-armhf) t=armv7-unknown-linux-musleabihf ;;
    linux-x86_64) t=x86_64-unknown-linux-musl ;;
    *) echo "[!] harmony-matter: unknown PLATFORM $PLATFORM" >&2; exit 1 ;;
esac
case "$PLATFORM" in
    linux-*)
        export RUSTFLAGS="-Clinker=rust-lld -Crelocation-model=static --remap-path-prefix=$HOME=/home"
        cargo build --locked --profile hub --target "$t" ;;
esac
mkdir -p "$(dirname "$out")"
cp "$CARGO_TARGET_DIR/$t/hub/harmony-matter" "$out"
chmod 755 "$out"
