#!/bin/bash
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# PLATFORM: the Hub system the plugins are for (harmony-ng payload/source/ota_source.h).
#   v4         uClibc-ng 1.0.24 (Bootlin 2017.05, 32-bit time_t): the binaries go to <plugin>/bin/
#              (committed: a dev install pulls them) and dist/<id>-plugin.tar.gz
#   v4-time64  uClibc-ng 1.0.59 (Bootlin 2026.08-1, 64-bit time_t, an ABI break): the binaries go
#              to build/v4-time64/<plugin>/bin/, the manifest gets "platform": "v4-time64", the
#              archive is dist/<id>-plugin-v4-time64.tar.gz. Build it before v4: the v4 build
#              writes repository.json and adds these archives as release blocks.
#   linux-arm64, linux-armhf, linux-x86_64
#              harmony-ng on generic Linux (harmony-ng-linux, e.g. Raspberry Pi, Debian, Alpine,
#              generic x86_64): BearSSL is linked statically, binaries go to build/<platform>/<plugin>/bin/,
#              manifest gets "platform": "<platform>" without requires_libs, and the archive is
#              dist/<id>-plugin-<platform>.tar.gz. With a musl toolchain (recommended for distro-
#              independent binaries), -static is enabled automatically. Override with TOOLCHAIN_BIN,
#              CROSS_PREFIX, or CC/AR/STRIP/READELF.
PLATFORM="${PLATFORM:-v4}"
# PLUGINS: only these, for example PLUGINS="wol xbox" (CI: the ones a change touches). The v4 build
# then leaves repository.json as it is. Not set, or "all": every plugin.
PLUGINS="${PLUGINS-all}"
wants() {
    case " $PLUGINS " in " all "|*" $1 "*) return 0 ;; *) return 1 ;; esac
}
IS_LINUX=0
case "$PLATFORM" in
    v4) TC_DIRS="mips32--uclibc--stable" ;;   # Bootlin 2017.05 unpacks without its version
    v4-time64) TC_DIRS="mips32--uclibc--stable-2026.08-1*" ;;
    linux-arm64|linux-armhf|linux-x86_64) TC_DIRS=""; IS_LINUX=1 ;;
    *) echo "[!] Unknown PLATFORM $PLATFORM (v4, v4-time64, linux-arm64, linux-armhf or linux-x86_64)" >&2; exit 1 ;;
esac
# Toolchain and BearSSL: TOOLCHAIN_BIN and BEARSSL_DIR when set (CI), else from the
# harmony-hub-control checkout next to this repo (or HARMONY_REPO_ROOT)
REPO_ROOT="${HARMONY_REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)/harmony-hub-control}"
if [ -z "${TOOLCHAIN_BIN:-}" ]; then
    for d in $TC_DIRS; do
        for t in "$REPO_ROOT"/build/toolchains/$d/bin; do
            [ -d "$t" ] && [ -z "${TOOLCHAIN_BIN:-}" ] && TOOLCHAIN_BIN="$t"
        done
    done
fi
if [ -n "${TOOLCHAIN_BIN:-}" ] && [ -d "$TOOLCHAIN_BIN" ]; then
    export PATH="$TOOLCHAIN_BIN:$PATH"
fi

pick_linux_tool() {
    local tool="$1"; shift
    for prefix in "$@"; do
        if command -v "${prefix}${tool}" >/dev/null 2>&1; then
            echo "${prefix}${tool}"
            return 0
        fi
    done
    return 1
}

if [ "$IS_LINUX" = 1 ]; then
    case "$PLATFORM" in
        linux-arm64)  LINUX_PREFIXES="aarch64-linux-musl- aarch64-buildroot-linux-musl- aarch64-linux-gnu-"; EXPECT_MACRO="__aarch64__" ;;
        linux-armhf)  LINUX_PREFIXES="arm-linux-musleabihf- arm-buildroot-linux-musleabihf- arm-linux-gnueabihf-"; EXPECT_MACRO="__arm__" ;;
        linux-x86_64) LINUX_PREFIXES="x86_64-linux-musl- x86_64-buildroot-linux-musl- x86_64-linux-gnu-"; EXPECT_MACRO="__x86_64__" ;;
    esac
    if [ -n "${CROSS_PREFIX:-}" ]; then
        LINUX_PREFIXES="$CROSS_PREFIX"
    fi
    CC="${CC:-$(pick_linux_tool gcc $LINUX_PREFIXES || true)}"
    if [ -z "$CC" ]; then
        if command -v gcc >/dev/null 2>&1 && printf '\n' | gcc -dM -E -x c - 2>/dev/null | grep -q "define $EXPECT_MACRO "; then
            CC="gcc"
        else
            echo "[!] No compiler found for $PLATFORM (tried prefixes: $LINUX_PREFIXES; set TOOLCHAIN_BIN or CC)" >&2
            exit 1
        fi
    fi
    CC_PREFIX="${CC%gcc}"
    AR="${AR:-${CC_PREFIX}ar}"
    STRIP="${STRIP:-${CC_PREFIX}strip}"
    READELF="${READELF:-${CC_PREFIX}readelf}"
else
    CC="mips-buildroot-linux-uclibc-gcc"
    AR="mips-buildroot-linux-uclibc-ar"
    STRIP="mips-buildroot-linux-uclibc-strip"
    READELF="mips-buildroot-linux-uclibc-readelf"
fi
# Unused functions and data dropped at link time (BearSSL is large, the plugins use little of it)
CFLAGS="-Wall -Os -s -ffunction-sections -fdata-sections -Wl,--gc-sections"

PLUGINS_ROOT="$SCRIPT_DIR"
for p in $PLUGINS; do
    [ "$p" = all ] || [ -d "$PLUGINS_ROOT/$p" ] || { echo "[!] PLUGINS: there is no plugin $p" >&2; exit 1; }
done
# The toolchain's C library / target decides the platform (as harmony-ng build/compile_all.sh reads
# it): a wrong TOOLCHAIN_BIN must not give plugins that name the other platform.
if [ "$IS_LINUX" = 1 ]; then
    CC_DEFS=$(printf '#include <features.h>\n' | $CC -dM -E -x c - 2>/dev/null || true)
    if ! printf '%s\n' "$CC_DEFS" | grep -q "define $EXPECT_MACRO "; then
        echo "[!] $(command -v $CC || echo $CC) does not define $EXPECT_MACRO for PLATFORM=$PLATFORM (set TOOLCHAIN_BIN or CC)" >&2
        exit 1
    fi
    if [ "$PLATFORM" = linux-armhf ] && ! printf '%s\n' "$CC_DEFS" | grep -q "define __ARM_PCS_VFP"; then
        echo "[!] $(command -v $CC || echo $CC) is not hard-float (missing __ARM_PCS_VFP) for PLATFORM=linux-armhf" >&2
        exit 1
    fi
    # Static link by default on musl (zero runtime library deps across all distros).
    # Override explicitly with STATIC=1 or STATIC=0.
    if [ -z "${STATIC:-}" ]; then
        if ! printf '%s\n' "$CC_DEFS" | grep -q 'define __GLIBC__' && ! printf '%s\n' "$CC_DEFS" | grep -q 'define __UCLIBC__'; then
            STATIC=1
        else
            STATIC=0
        fi
    fi
    if [ "$STATIC" = 1 ]; then
        CFLAGS="$CFLAGS -static"
    fi
else
    if printf '#include <features.h>\n' | $CC -dM -E -x c - 2>/dev/null | grep -q '__UCLIBC_USE_TIME64__'; then
        CC_PLATFORM=v4-time64
    else
        CC_PLATFORM=v4
    fi
    if [ "$CC_PLATFORM" != "$PLATFORM" ]; then
        echo "[!] $(command -v $CC || echo $CC) builds for $CC_PLATFORM, not PLATFORM=$PLATFORM (set TOOLCHAIN_BIN)" >&2
        exit 1
    fi
fi
if [ "$PLATFORM" = v4 ]; then
    OUT="$PLUGINS_ROOT"
    SUFFIX=""
else
    OUT="$PLUGINS_ROOT/build/$PLATFORM"
    SUFFIX="-$PLATFORM"
fi
BEARSSL_DIR="${BEARSSL_DIR:-$REPO_ROOT/build/tmp/bearssl}"
if [ ! -d "$BEARSSL_DIR/src" ]; then
    echo "[!] BearSSL sources not found in $BEARSSL_DIR (set BEARSSL_DIR)" >&2
    exit 1
fi

echo "=== Building Harmony-NG Plugins for $PLATFORM ==="
echo "Toolchain: $(command -v $CC)"
echo "Plugins directory: $PLUGINS_ROOT"

# 1. BearSSL static library, one per platform (rebuilt when the stamp of its build flags differs)
BEARSSL_FLAGS="-Os -fPIC -ffunction-sections -fdata-sections"
BEARSSL_LIB_DIR="$PLUGINS_ROOT/build/$PLATFORM/bearssl"
if [ ! -f "$BEARSSL_LIB_DIR/libbearssl.a" ] || [ "$(cat "$BEARSSL_LIB_DIR/libbearssl.flags" 2>/dev/null)" != "$BEARSSL_FLAGS" ]; then
    echo "[*] Compiling BearSSL library for $PLATFORM..."
    mkdir -p "$BEARSSL_LIB_DIR"
    (
        cd "$BEARSSL_LIB_DIR"
        rm -f libbearssl.a ./*.o
        C_FILES=$(find "$BEARSSL_DIR/src" -name '*.c' ! -name 'brssl.c' ! -name 'test_*.c')
        $CC $BEARSSL_FLAGS -I"$BEARSSL_DIR/inc" -I"$BEARSSL_DIR/src" -c $C_FILES
        $AR rcs libbearssl.a ./*.o
        rm -f ./*.o
        echo "$BEARSSL_FLAGS" > libbearssl.flags
        echo "[+] libbearssl.a built: $(ls -lh libbearssl.a | awk '{print $5}')"
    )
fi

if [ "$IS_LINUX" = 1 ]; then
    # Generic Linux devices have plenty of storage: link BearSSL statically so plugins
    # do not depend on a matching libbearssl.so.0 on the host.
    BEARSSL_LINK="-I$BEARSSL_DIR/inc $BEARSSL_LIB_DIR/libbearssl.a"
else
    # The Hub's /data/harmony/lib/libbearssl.so.0 (firmware with shared BearSSL): same commit, same
    # exported names. The plugins link it instead of a static copy (android-tv: 36 KB, not 100 KB),
    # and list it in "requires_libs". Only for linking: the archive ships no library.
    BEARSSL_SO_DIR="$PLUGINS_ROOT/build/$PLATFORM/bearssl_so"
    mkdir -p "$BEARSSL_SO_DIR"
    { echo "{ global:"; grep -v '^#' "$PLUGINS_ROOT/scripts/bearssl_exports.txt" | sed '/^$/d; s/$/;/'; echo "local: *; };"; } > "$BEARSSL_SO_DIR/exports.map"
    $CC -shared -s -Wl,--gc-sections -Wl,--version-script="$BEARSSL_SO_DIR/exports.map" \
        -Wl,-soname,libbearssl.so.0 -o "$BEARSSL_SO_DIR/libbearssl.so.0" \
        -Wl,--whole-archive "$BEARSSL_LIB_DIR/libbearssl.a" -Wl,--no-whole-archive
    BEARSSL_LINK="-I$BEARSSL_DIR/inc -L$BEARSSL_SO_DIR -l:libbearssl.so.0"
fi

if wants openwebif; then
    mkdir -p "$OUT/openwebif/bin"
    $CC $CFLAGS -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/openwebif/openwebif.c" -o "$OUT/openwebif/bin/openwebif"
    $STRIP "$OUT/openwebif/bin/openwebif"
fi

# 2. roku-ecp
if wants roku-ecp; then
    echo "[*] Compiling roku-ecp..."
    mkdir -p "$OUT/roku-ecp/bin"
    $CC $CFLAGS "$PLUGINS_ROOT/roku-ecp/roku_ecp.c" -o "$OUT/roku-ecp/bin/roku_ecp"
    $STRIP "$OUT/roku-ecp/bin/roku_ecp"
    echo "[+] roku_ecp binary built: $(ls -lh "$OUT/roku-ecp/bin/roku_ecp" | awk '{print $5}')"
fi

# 3. ps5-wake
if wants ps5-wake; then
    echo "[*] Compiling ps5-wake..."
    mkdir -p "$OUT/ps5-wake/bin"
    $CC $CFLAGS "$PLUGINS_ROOT/ps5-wake/ps5_wake.c" -o "$OUT/ps5-wake/bin/ps5_wake"
    $STRIP "$OUT/ps5-wake/bin/ps5_wake"
    $CC $CFLAGS "$PLUGINS_ROOT/ps5-wake/ps5_page.c" -o "$OUT/ps5-wake/bin/ps5_page"
    $STRIP "$OUT/ps5-wake/bin/ps5_page"
    cp "$PLUGINS_ROOT/ps5-wake/ps5_wake_helper.sh" "$OUT/ps5-wake/bin/ps5_wake_helper.sh"
    chmod +x "$OUT/ps5-wake/bin/ps5_wake_helper.sh"
    echo "[+] ps5_wake binary built: $(ls -lh "$OUT/ps5-wake/bin/ps5_wake" | awk '{print $5}')"
fi

# 4. switch2-wake
if wants switch2-wake; then
    echo "[*] Compiling switch2-wake..."
    mkdir -p "$OUT/switch2-wake/bin"
    $CC $CFLAGS "$PLUGINS_ROOT/switch2-wake/switch2_wake.c" -o "$OUT/switch2-wake/bin/switch2_wake"
    $STRIP "$OUT/switch2-wake/bin/switch2_wake"
    echo "[+] switch2_wake binary built: $(ls -lh "$OUT/switch2-wake/bin/switch2_wake" | awk '{print $5}')"
fi

# 5. Plugins on the shared headers in common/: build_c <dir> <source> <binary> [link flags]
build_c() {
    wants "$1" || return 0
    echo "[*] Compiling $1..."
    mkdir -p "$OUT/$1/bin"
    $CC $CFLAGS -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/$1/$2" -o "$OUT/$1/bin/$3" ${4:-}
    $STRIP "$OUT/$1/bin/$3"
    echo "[+] $3 binary built: $(ls -lh "$OUT/$1/bin/$3" | awk '{print $5}')"
}
build_c wol wol.c wol
build_c sony-bravia sony_bravia.c sony_bravia
build_c sony-audio sony_audio.c sony_audio
build_c sony-theatre-quad sony_theatre_quad.c sony_theatre_quad
build_c onkyo-eiscp onkyo_eiscp.c onkyo_eiscp
build_c yamaha-musiccast yamaha_musiccast.c yamaha_musiccast
build_c denon-avr denon_avr.c denon_avr
build_c samsung-tv samsung_tv.c samsung_tv "$BEARSSL_LINK"
build_c samsung-soundbar samsung_soundbar.c samsung_soundbar "$BEARSSL_LINK"
build_c lg-webos lg_webos.c lg_webos "$BEARSSL_LINK"
build_c fire-tv fire_tv.c fire_tv "$BEARSSL_LINK"
build_c android-adb android_adb.c android_adb "$BEARSSL_LINK"
build_c ps5-remote ps5_remote.c ps5_remote "$BEARSSL_LINK"
build_c ps5-ava ps5_ava.c ps5_ava "$PLUGINS_ROOT/ps5-ava/third_party/monocypher/monocypher.c"
build_c apple-tv apple_tv.c apple_tv "$BEARSSL_LINK"
build_c sonos-upnp sonos_upnp.c sonos_upnp
build_c sky-q skyq_plugin.c skyq "$PLUGINS_ROOT/sky-q/skyq_protocol.c"
build_c wiim wiim.c wiim "$BEARSSL_LINK"
build_c eversolo eversolo.c eversolo
build_c weather weather.c weather
build_c music-assistant music_assistant.c music_assistant "$BEARSSL_LINK"
build_c roon roon.c roon "$BEARSSL_LINK"
build_c lyrion lyrion.c lyrion
build_c mantelmount-udp mantelmount_udp.c mantelmount_udp
build_c xbox xbox.c xbox "$BEARSSL_LINK"

# The template and events.h: only compiled, so that they build for every platform
$CC $CFLAGS -Werror -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/template/my_plugin.c" -o "$PLUGINS_ROOT/build/$PLATFORM/my_plugin"

# Plugins for some platforms only: their manifest's "platforms" lists them (none: every platform)
for_platform() {
    python3 -c 'import json,sys; m = json.load(open(sys.argv[1], encoding="utf-8-sig")); sys.exit(sys.argv[2] not in m.get("platforms", [sys.argv[2]]))' \
        "$PLUGINS_ROOT/$1/manifest.json" "$PLATFORM"
}
ONLY_SOME=""
# hdmi-cec: the Linux HDMI-CEC adapter (/dev/cec0, e.g. a Raspberry Pi's HDMI port); a Hub has none
if wants hdmi-cec && for_platform hdmi-cec; then
    build_c hdmi-cec hdmi_cec.c hdmi_cec
    ONLY_SOME="$ONLY_SOME hdmi-cec"
fi

# harmony-matter: Rust (rs-matter), so it needs more than the C toolchain (harmony-matter/build.sh).
# A local build without that leaves it out, and says so; in CI (CI is set there) it must build.
can_build_matter() {
    [ -z "${CI:-}" ] || return 0
    command -v cargo >/dev/null 2>&1 || return 1
    case "$PLATFORM" in
        v4|v4-time64) [ -n "${MATTER_TOOLCHAIN_BIN:-}" ] ;;
        *) command -v rustup >/dev/null 2>&1 ;;
    esac
}
export SKIPPED_PLUGINS=""
if ! wants harmony-matter; then
    :
elif can_build_matter; then
    echo "[*] Compiling harmony-matter (Rust)..."
    mkdir -p "$OUT/harmony-matter/bin"
    PLATFORM="$PLATFORM" sh "$PLUGINS_ROOT/harmony-matter/build.sh" "$OUT/harmony-matter/bin/harmony-matter"
    [ "$OUT" = "$PLUGINS_ROOT" ] || cp "$PLUGINS_ROOT/harmony-matter/bin/run" "$OUT/harmony-matter/bin/run"
    chmod +x "$OUT/harmony-matter/bin/run"
    ONLY_SOME="$ONLY_SOME harmony-matter"
else
    echo "[-] harmony-matter left out: it needs Rust, and MATTER_TOOLCHAIN_BIN for a Hub (harmony-matter/README.md)"
    SKIPPED_PLUGINS="harmony-matter"
fi

# 6. android-tv
if wants android-tv; then
    echo "[*] Compiling android-tv with the Hub's BearSSL..."
    mkdir -p "$OUT/android-tv/bin"
    $CC $CFLAGS -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/android-tv/android_tv.c" -o "$OUT/android-tv/bin/android_tv" $BEARSSL_LINK
    $STRIP "$OUT/android-tv/bin/android_tv"
    echo "[+] android_tv binary built: $(ls -lh "$OUT/android-tv/bin/android_tv" | awk '{print $5}')"
fi

# The plugins run on the Linux 6.18 Hub system (shared uClibc-ng, the toolchain's own C library):
# the stock uClibc 0.9.30 limits (no <ctype.h>, __ctype_*_loc) are gone. (harmony-matter is static
# and needs no library.)
for b in openwebif/bin/openwebif roku-ecp/bin/roku_ecp ps5-wake/bin/ps5_wake ps5-wake/bin/ps5_page switch2-wake/bin/switch2_wake wol/bin/wol \
         sony-bravia/bin/sony_bravia sony-audio/bin/sony_audio sony-theatre-quad/bin/sony_theatre_quad onkyo-eiscp/bin/onkyo_eiscp yamaha-musiccast/bin/yamaha_musiccast denon-avr/bin/denon_avr fire-tv/bin/fire_tv android-adb/bin/android_adb samsung-tv/bin/samsung_tv samsung-soundbar/bin/samsung_soundbar lg-webos/bin/lg_webos ps5-remote/bin/ps5_remote \
         ps5-ava/bin/ps5_ava android-tv/bin/android_tv apple-tv/bin/apple_tv sonos-upnp/bin/sonos_upnp sky-q/bin/skyq wiim/bin/wiim eversolo/bin/eversolo weather/bin/weather music-assistant/bin/music_assistant roon/bin/roon lyrion/bin/lyrion mantelmount-udp/bin/mantelmount_udp xbox/bin/xbox \
         $(for p in ${ONLY_SOME/harmony-matter/}; do ls "$OUT/$p/bin/" | sed "s|^|$p/bin/|"; done); do
    wants "${b%%/*}" || continue
    # A library other than libc must be in the manifest's requires_libs: the Hub then refuses
    # the install on firmware without it, instead of a plugin that cannot start
    for lib in $($READELF -d "$OUT/$b" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'); do
        # the C library and its loader
        case "$lib" in libc.so.*|ld-uClibc.so.*|ld-linux*.so.*|ld-musl-*.so.*) continue ;; esac
        if [ "$IS_LINUX" = 1 ]; then
            echo "[!] $b unexpectedly needs shared library $lib on $PLATFORM" >&2
            exit 1
        fi
        if ! python3 -c 'import json,sys; sys.exit(sys.argv[2] not in json.load(open(sys.argv[1], encoding="utf-8-sig")).get("requires_libs", []))' \
            "$PLUGINS_ROOT/${b%%/*}/manifest.json" "$lib"; then
            echo "[!] $b needs $lib, which ${b%%/*}/manifest.json does not list in requires_libs" >&2
            exit 1
        fi
    done
done

# 7. Package into dist/. The archives are reproducible (sorted names, no times or owners, modes
# not taken from the umask: 0644/0755), so the same binaries always give the same SHA-256.
mkdir -p "$PLUGINS_ROOT/dist"
for p in openwebif roku-ecp ps5-wake switch2-wake wol sony-bravia sony-audio sony-theatre-quad onkyo-eiscp yamaha-musiccast denon-avr fire-tv android-adb samsung-tv samsung-soundbar lg-webos ps5-remote ps5-ava android-tv apple-tv sonos-upnp sky-q wiim eversolo weather music-assistant roon lyrion mantelmount-udp xbox $ONLY_SOME; do
    wants "$p" || continue
    echo "[*] Packaging $p..."
    if [ "$PLATFORM" != v4 ]; then
        # the manifest names the platform: the Hub refuses a plugin of another platform.
        # On linux-* BearSSL is statically linked, so drop requires_libs.
        python3 -c '
import json, sys
m = json.load(open(sys.argv[1], encoding="utf-8-sig"))
m["platform"] = sys.argv[3]
m.pop("platforms", None)  # which platforms it is built for: of no use to the Hub
if sys.argv[4] == "1":
    m.pop("requires_libs", None)
open(sys.argv[2], "w", encoding="utf-8", newline="\n").write(json.dumps(m, indent=2, ensure_ascii=False) + "\n")
' "$PLUGINS_ROOT/$p/manifest.json" "$OUT/$p/manifest.json" "$PLATFORM" "$IS_LINUX"
    fi
    tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
        -cf - -C "$OUT/${p}" manifest.json bin/ | gzip -n -9 > "$PLUGINS_ROOT/dist/${p}-plugin${SUFFIX}.tar.gz"
    echo "[+] Created dist/${p}-plugin${SUFFIX}.tar.gz ($(ls -lh "$PLUGINS_ROOT/dist/${p}-plugin${SUFFIX}.tar.gz" | awk '{print $5}'))"
done

# 7b. Data-only plugins, every manifest with "platform": "any": manifest.json alone, no binary.
# One archive serves both platforms, so only the v4 build makes it.
if [ "$PLATFORM" = v4 ]; then
    DATA_ONLY=$(python3 -c 'import glob, json, os, sys
for m in sorted(glob.glob(os.path.join(sys.argv[1], "*", "manifest.json"))):
    if json.load(open(m, encoding="utf-8-sig")).get("platform") == "any": print(os.path.basename(os.path.dirname(m)))' "$PLUGINS_ROOT")
    for p in $DATA_ONLY; do
        wants "$p" || continue
        echo "[*] Packaging $p (data only)..."
        python3 -c 'import json,sys; m=json.load(open(sys.argv[1], encoding="utf-8-sig")); sys.exit(0 if m.get("platform") == "any" and not m.get("entrypoint") and not m.get("files") else "data-only plugin: platform any, no entrypoint or files")' \
            "$PLUGINS_ROOT/$p/manifest.json"
        tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
            -cf - -C "$PLUGINS_ROOT/$p" manifest.json | gzip -n -9 > "$PLUGINS_ROOT/dist/${p}-plugin.tar.gz"
        echo "[+] Created dist/${p}-plugin.tar.gz"
    done
fi

# 8. repository.json from the manifests, with the SHA-256 of each archive just built (for local
# testing: the release workflow rewrites it from the published release assets). The v4 build
# writes it: v4-time64 archives in dist/ become release blocks of their entries. It needs every archive.
if [ "$PLATFORM" = v4 ] && [ "$PLUGINS" = all ]; then
    python3 "$PLUGINS_ROOT/scripts/gen_repository.py" "$PLUGINS_ROOT" "$PLUGINS_ROOT/dist"
fi
echo "=== Plugins compiled and packaged successfully: ${PLUGINS:-none} ==="
