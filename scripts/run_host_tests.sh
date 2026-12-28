#!/bin/bash
# Host tests of the plugins (x86 gcc, no Hub needed):
#  - device templates: checked against the Hub's limits, devices/index.json up to date
#  - gen_repository.py: the release every Hub runs at the top level, newer ones in "next"
#  - android-tv key names, app links and generated client certificate (test_android_tv.c)
#  - android-tv against a fake TV over TLS (test_fake_tv.py: holds, releases owed to the TV,
#    stale repeats, errors, a TV that does not ping, lost sessions, the device state reports)
# Needs gcc, python3, openssl, and BearSSL sources in BEARSSL_DIR. Host BearSSL is built once
# into $WORK/bearssl_host.
#
# Without settings every test runs, one after the other. CI runs them on several machines at the
# same time: HOST_GROUP=<1..HOST_GROUPS> HOST_GROUPS=<n> runs one group (scripts/host_groups.sh deals
# them by their times in scripts/host_test_times.txt), HOST_GROUP=rust runs only harmony-matter, which
# is in none of the numbered groups. A new test: a build_tv line needs nothing more; any other block
# goes into "if mine <name>; then ... fi" (outside of it, it runs in every group).
# PLUGINS="wol xbox" runs only the tests of these plugins, and the checks that belong to none (CI: the
# plugins a change touches, scripts/changed_plugins.py). Not set, or "all": every plugin.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

HOST_GROUP=${HOST_GROUP-}
HOST_GROUPS=${HOST_GROUPS-}
export PLUGINS="${PLUGINS-all}" # host_groups.sh deals only the tests of these
for p in $PLUGINS; do
    [ "$p" = all ] || [ -d "$ROOT/$p" ] || { echo "[!] PLUGINS: there is no plugin $p" >&2; exit 1; }
done
case "$HOST_GROUP:$HOST_GROUPS" in
    :|rust:) ;;
    *) sh "$ROOT/scripts/host_groups.sh" "$HOST_GROUPS" "$HOST_GROUP" check ;; # refuses a wrong group
esac
RAN=0
# Does this machine run the test <name>? Counts the ones that it runs.
mine() {
    local g
    case " $PLUGINS " in " all "|*" ${1%%[:/]*} "*) ;; *) return 1 ;; esac
    case "$HOST_GROUP" in
        '') ;;
        rust) [ "$1" = harmony-matter ] || return 1 ;;
        *)  [ "$1" != harmony-matter ] || return 1
            # "if mine" and "mine ||" switch "set -e" off: a failure has to stop the script here
            g=$(sh "$ROOT/scripts/host_groups.sh" "$HOST_GROUPS" "$1") || { echo "[!] no group for $1" >&2; exit 1; }
            [ "$g" = "$HOST_GROUP" ] || return 1 ;;
    esac
    RAN=$((RAN + 1))
}

bash "$ROOT/scripts/test_host_groups.sh"
echo "[*] which plugins a change needs"
python3 "$ROOT/scripts/test_changed_plugins.py"
echo "[*] device templates (devices/*.json and devices/index.json)"
python3 "$ROOT/scripts/device_templates.py" "$ROOT"
python3 "$ROOT/scripts/test_device_templates.py"
echo "[*] repository.json generator (top level and next releases)"
python3 "$ROOT/scripts/test_gen_repository.py"
bash "$ROOT/scripts/test_publish_index.sh"
python3 "$ROOT/scripts/test_publish_releases.py"
echo "[*] BD Remote plugins (ps3-bd-remote input, ps3 output): one code space"
python3 "$ROOT/scripts/check_bd_plugins.py" "$ROOT"
: "${BEARSSL_DIR:?set BEARSSL_DIR to the BearSSL source tree}"
WORK="${WORK:-$ROOT/build/host_tests}"
LIB="$WORK/bearssl_host/libbearssl.a"
mkdir -p "$WORK"
if mine openwebif; then
    echo "[*] OpenWebif against a simulated receiver"
    gcc -Wall -Werror -I"$ROOT/common" "$ROOT/openwebif/openwebif.c" -o "$WORK/openwebif"
    timeout 30 python3 "$ROOT/openwebif/test.py" "$WORK/openwebif"
fi

# harmony-matter does not use it
if [ "$HOST_GROUP" != rust ] && [ -n "$PLUGINS" ] && [ ! -f "$LIB" ]; then
    echo "[*] Building BearSSL for the host..."
    mkdir -p "$WORK/bearssl_host/o"
    (cd "$BEARSSL_DIR" && find src -name '*.c' -print0 | OUT="$WORK/bearssl_host/o" xargs -0 -n 1 -P "$(nproc)" \
        sh -c 'gcc -O2 -Iinc -Isrc -c "$1" -o "$OUT/$(echo "$1" | tr / _).o"' sh)
    ar rcs "$LIB" "$WORK"/bearssl_host/o/*.o
fi

if mine android-tv; then
    echo "[*] android-tv self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/android-tv/test_android_tv.c" "$LIB" -o "$WORK/atv_selfcheck"
    "$WORK/atv_selfcheck"

    echo "[*] android-tv fake TV"
    E2E="$WORK/atv_e2e"
    rm -rf "$E2E" && mkdir -p "$E2E"
    gcc -Wall -Werror -DATV_DATA_DIR="\"$E2E/data\"" -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        "$ROOT/android-tv/android_tv.c" "$LIB" -o "$E2E/android_tv"
    timeout 180 python3 "$ROOT/android-tv/test_fake_tv.py" "$E2E/android_tv" "$E2E" || {
        echo "--- plugin log ---"; cat "$E2E/plugin.log"; exit 1; }
fi
if mine android-tv:state; then
    echo "[*] android-tv device state, against a fake TV and a fake Hub"
    E2E="$WORK/atv_state"
    rm -rf "$E2E" && mkdir -p "$E2E"
    gcc -Wall -Werror -DATV_DATA_DIR="\"$E2E/data\"" -I"$BEARSSL_DIR/inc" -I"$ROOT/common" -DHUB_API_PORT=18089 \
        -DINVENTORY_MS=400 -DATV_HEARTBEAT_MS=2000 -DATV_ACTIVE_MS=4000 -DATV_STATE_RETRY_MS=6000 -DATV_STATE_SOON_MS=400 \
        -DATV_STATE_SOON_FOR_MS=3000 -DATV_STATE_REFUSED_MS=1000 -DATV_STATE_STABLE_MS=2000 \
        "$ROOT/android-tv/android_tv.c" "$LIB" -o "$E2E/android_tv"
    timeout 240 python3 "$ROOT/android-tv/test_fake_tv.py" "$E2E/android_tv" "$E2E" state || {
        echo "--- plugin log ---"; cat "$E2E/plugin.log"; exit 1; }
fi

if mine roku-ecp; then
    echo "[*] roku-ecp fake Roku"
    gcc -Wall -Werror "$ROOT/roku-ecp/roku_ecp.c" -o "$WORK/roku_ecp"
    timeout 60 python3 "$ROOT/roku-ecp/test_fake_roku.py" "$WORK/roku_ecp" "$WORK/roku_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/roku_e2e/plugin.log"; exit 1; }
fi

if mine sky-q; then
    echo "[*] sky-q mock box"
    gcc -Wall -Werror -DHUB_API_PORT=18089 -I"$ROOT/common" "$ROOT/sky-q/skyq_plugin.c" "$ROOT/sky-q/skyq_protocol.c" -o "$WORK/skyq"
    timeout 180 python3 "$ROOT/sky-q/tests/mock_skyq.py" "$WORK/skyq" "$WORK/skyq_e2e"
fi

if mine ps5-wake; then
    echo "[*] ps5-wake self-check"
    gcc -Wall -Werror -Wno-unused-function "$ROOT/ps5-wake/test_ps5_wake.c" -o "$WORK/ps5_selfcheck"
    "$WORK/ps5_selfcheck"
    gcc -Wall -Werror "$ROOT/ps5-wake/ps5_page.c" -o "$WORK/ps5_page"
    sh -n "$ROOT/ps5-wake/ps5_wake_helper.sh"
    echo "[*] ps5-wake on-demand fake hub_btstack"
    mkdir -p "$WORK/ps5_e2e"
    gcc -Wall -Werror -DHUB_BTSTACK_SOCK="\"$WORK/ps5_e2e/bt.sock\"" "$ROOT/ps5-wake/ps5_wake.c" -o "$WORK/ps5_wake"
    timeout 60 python3 "$ROOT/ps5-wake/test_ps5_wake_ondemand.py" "$WORK/ps5_wake" "$WORK/ps5_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/ps5_e2e/plugin.log"; exit 1; }
fi

if mine switch2-wake; then
    echo "[*] switch2-wake self-check"
    gcc -Wall -Werror -Wno-unused-function "$ROOT/switch2-wake/test_switch2_wake.c" -o "$WORK/switch2_selfcheck"
    "$WORK/switch2_selfcheck"
    echo "[*] switch2-wake fake hub_btstack"
    mkdir -p "$WORK/switch2_e2e"
    gcc -Wall -Werror -DHUB_BTSTACK_SOCK="\"$WORK/switch2_e2e/bt.sock\"" "$ROOT/switch2-wake/switch2_wake.c" -o "$WORK/switch2_wake"
    timeout 60 python3 "$ROOT/switch2-wake/test_fake_btstack.py" "$WORK/switch2_wake" "$WORK/switch2_e2e"
fi

if mine onkyo-eiscp:self-check; then
    echo "[*] onkyo-eiscp self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/onkyo-eiscp/test_onkyo_eiscp.c" -o "$WORK/onkyo_eiscp_selfcheck"
    "$WORK/onkyo_eiscp_selfcheck"
fi
if mine yamaha-musiccast:self-check; then
    echo "[*] yamaha-musiccast self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/yamaha-musiccast/test_yamaha_musiccast.c" -o "$WORK/yamaha_musiccast_selfcheck"
    "$WORK/yamaha_musiccast_selfcheck"
fi
if mine denon-avr:self-check; then
    echo "[*] denon-avr self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/denon-avr/test_denon_avr.c" -o "$WORK/denon_avr_selfcheck"
    "$WORK/denon_avr_selfcheck"
fi

if mine wol; then
    echo "[*] wol"
    gcc -Wall -Werror -I"$ROOT/common" "$ROOT/wol/wol.c" -o "$WORK/wol"
    timeout 60 python3 "$ROOT/wol/test_wol.py" "$WORK/wol" "$WORK/wol_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/wol_e2e/plugin.log"; exit 1; }
fi

if mine mantelmount-udp; then
    echo "[*] mantelmount-udp against a fake mount"
    gcc -Wall -Werror -I"$ROOT/common" "$ROOT/mantelmount-udp/mantelmount_udp.c" -o "$WORK/mantelmount_udp"
    timeout 60 python3 "$ROOT/mantelmount-udp/test_fake_mount.py" "$WORK/mantelmount_udp" "$WORK/mantelmount_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/mantelmount_e2e/plugin.log"; exit 1; }
fi

# Plugins on common/ against fake devices (scripts/fake_ws.py): build_tv <dir> <source> <test> [cflags]
build_tv() {
    local d=$1 src=$2 t=$3
    shift 3
    mine "$d/$t${PART:+:$PART}" || return 0
    echo "[*] $d against a fake device"
    gcc -Wall -Werror -I"$ROOT/common" -I"$BEARSSL_DIR/inc" "$@" "$ROOT/$d/$src" "$LIB" -o "$WORK/$d"
    rm -rf "$WORK/${d}_e2e"
    timeout 180 python3 "$ROOT/$d/$t" "$WORK/$d" "$WORK/${d}_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/${d}_e2e/plugin.log"; exit 1; }
}
if mine apple-tv:self-check; then
    echo "[*] apple-tv self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/apple-tv/test_apple_tv.c" "$LIB" -o "$WORK/apple_tv_selfcheck"
    "$WORK/apple_tv_selfcheck"
fi

build_tv apple-tv apple_tv.c test_fake_apple_tv.py
build_tv sony-bravia sony_bravia.c test_fake_bravia.py -DBRAVIA_PORT=18080 -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DBRAVIA_STATE_INTERVAL_MS=1200 -DBRAVIA_OFFLINE_MAX_MS=4000
build_tv sony-audio sony_audio.c test_fake_sony_audio.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DPOLL_ACTIVE_MS=300 -DPOLL_IDLE_MS=300 -DMIN_REPORT_GAP_MS=250 -DOFFLINE_RETRY_MS=1500
build_tv sony-theatre-quad sony_theatre_quad.c test_fake_quad.py
build_tv fire-tv fire_tv.c test_fake_fire_tv.py -DTV_PORT=18080 -DDIAL_PORT=18009 -DWAKE_WAIT_MS=1500
if mine android-adb:self-check; then
    echo "[*] android-adb self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        "$ROOT/android-adb/test_android_adb.c" "$LIB" -o "$WORK/adb_selfcheck"
    "$WORK/adb_selfcheck" "$WORK/adb_selfcheck_data"
fi
build_tv android-adb android_adb.c test_fake_adb.py -DREPLY_MS=1000 -DRUN_MS=3000 -DPAIR_MS=4000 -DHID_RETRY_MS=2000
TV=(-DIDLE_PING_MS=1500 -DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DPOLL_MS=400 -DPOLL_SILENT_MS=800 -DPOLL_FAST_MS=150
    -DFAST_FOR_MS=2500 -DPOLL_WAIT_MS=500 -DLOOKUP_AGAIN_MS=1500 -DHEARTBEAT_MS=2500 -DHOLD_REPORT_MS=1800 -DSTILL_MS=1000
    -include "$ROOT/samsung-tv/test_net.h")
PART=keys build_tv samsung-tv samsung_tv.c test_fake_samsung.py "${TV[@]}"
PART=state build_tv samsung-tv samsung_tv.c test_fake_samsung.py "${TV[@]}"
build_tv samsung-tv samsung_tv.c test_ip_control.py -DHUB_API_PORT=18089
build_tv samsung-tv samsung_tv.c test_commands.py -DHUB_API_PORT=18089 -DIPC_REST_MS=2000
build_tv samsung-tv samsung_tv.c test_apps.py -DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DPOLL_MS=400 -DHEARTBEAT_MS=2500 -DHOLD_REPORT_MS=1800 \
    -DPOLL_SILENT_MS=800 -DPOLL_FAST_MS=150 -DFAST_FOR_MS=2500 -DREAD_MS=1000 -DREAD_SOON_MS=300 -DLIST_OLD_MS=1500 -DIPC_REST_MS=2000
build_tv samsung-tv samsung_tv.c test_events.py -DHUB_API_PORT=18089 -DHEARTBEAT_MS=60000 -DPOLL_MS=20000 -DPOLL_SILENT_MS=20000 -DPOLL_FAST_MS=500 -DFAST_FOR_MS=15000 -DREAD_MS=60000
build_tv samsung-tv samsung_tv.c test_wake.py -DHUB_API_PORT=18089 -DWAKE_FOR_MS=12000
build_tv samsung-tv samsung_tv.c test_state.py -DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DPOLL_MS=400 -DPOLL_SILENT_MS=800 \
    -DPOLL_FAST_MS=150 -DFAST_FOR_MS=2500 -DPOLL_WAIT_MS=500 -DHEARTBEAT_MS=2500 -DHOLD_REPORT_MS=1800 -DREAD_MS=1000 \
    -DREAD_SOON_MS=300 -DIPC_REST_MS=2000 -DUPNP_SEARCH_MS=1000 '-DSSDP_ADDR="127.0.0.1"' -DSSDP_PORT=19900
BAR=(-DHUB_API_PORT=18089 -DINVENTORY_MS=500 -DREAD_MS=4000 -DREAD_UPNP_MS=800 -DREAD_SOON_MS=300 -DRETRY_MS=300 -DHEARTBEAT_MS=2500
    -DGET_MS=700 -DJUST_ON_MS=1000 -DWAKE_FOR_MS=12000 -DREST_MS=1000 -DSEARCH_MS=1200 -DUPNP_SEARCH_MS=1000 '-DSSDP_ADDR="127.0.0.1"' -DSSDP_PORT=19900
    -DREAD_IPC_MS=700 -DREAD_SLOW_MS=1500 -DREAD_OFF_MS=1200 -DTOKEN_GAP_MS=1000 -DSOUND_KEY_MS=200 -include "$ROOT/samsung-tv/test_net.h")
PART=commands build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
PART=sound build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
PART=state build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
PART=finding build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py "${BAR[@]}"
build_tv samsung-soundbar samsung_soundbar.c test_ip_control.py "${BAR[@]}"
PART=events build_tv samsung-soundbar samsung_soundbar.c test_soundbar.py -DHUB_API_PORT=18089 -DHEARTBEAT_MS=60000
PART=events build_tv samsung-soundbar samsung_soundbar.c test_ip_control.py -DHUB_API_PORT=18089 -DHEARTBEAT_MS=60000 -DREAD_IPC_MS=60000 -DREAD_SLOW_MS=60000 \
    -DREAD_OFF_MS=60000
build_tv lg-webos lg_webos.c test_fake_lg.py -DIDLE_PING_MS=1500
if mine sonos-upnp:self-check; then
    echo "[*] sonos-upnp self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/sonos-upnp/test_sonos_upnp.c" -o "$WORK/sonos_upnp_selfcheck"
    "$WORK/sonos_upnp_selfcheck"
fi
build_tv sonos-upnp sonos_upnp.c test_fake_sonos.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
build_tv sonos-upnp sonos_upnp.c test_household.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -DSONOS_ADD_TIMEOUT_MS=5000 -DSTEP_TTL_MS=1200
build_tv sonos-upnp sonos_upnp.c test_state.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -DHUB_API_PORT=18089 -DSTATE_POLL_MS=800 -DSTATE_HEARTBEAT_MS=3000 \
    -DINVENTORY_MS=1500
build_tv sonos-upnp sonos_upnp.c test_now_playing.py -DSONOS_TIMEOUT_MS=1000 '-DSSDP_ADDR="127.0.0.1"' \
    -DSSDP_PORT=19900 -DSSDP_WAIT_MS=600 -DHUB_API_PORT=18090 -DSTATE_POLL_MS=800 -DSTATE_HEARTBEAT_MS=3000 \
    -DINVENTORY_MS=1500
build_tv music-assistant music_assistant.c test_fake_ma.py -DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 \
    -DRETRY_MS=500 -DJOB_TTL_MS=2500 -DRESULT_TIMEOUT_MS=1500 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
ROON=(-DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 -DRETRY_MS=500 -DJOB_TTL_MS=2500
    -DANSWER_MS=1500 -DQUIET_MS=2500 -DPAIR_MS=4000 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve)
PART=keys build_tv roon roon.c test_fake_roon.py "${ROON[@]}"
PART=app build_tv roon roon.c test_fake_roon.py "${ROON[@]}"
LYRION=(-DHUB_API_PORT=18090 -DINVENTORY_MS=1500 -DSTATE_HEARTBEAT_MS=3000 -DRETRY_MS=500 -DJOB_TTL_MS=2500
    -DANSWER_MS=1500 -DTELL_S=1 -DPAIR_MS=4000 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve)
PART=keys build_tv lyrion lyrion.c test_fake_lyrion.py "${LYRION[@]}"
PART=app build_tv lyrion lyrion.c test_fake_lyrion.py "${LYRION[@]}"
PART=outages build_tv lyrion lyrion.c test_fake_lyrion.py "${LYRION[@]}"
if mine weather; then
    echo "[*] weather against a fake Open-Meteo"
    "$ROOT/weather/run_tests.sh" "$WORK/weather_e2e"
fi
if mine ps5-remote; then
    echo "[*] ps5-remote self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        "$ROOT/ps5-remote/test_ps5_remote.c" "$LIB" -o "$WORK/ps5_remote_selfcheck"
    "$WORK/ps5_remote_selfcheck"
    echo "[*] ps5-remote fake PS5"
    E2E_PS5="$WORK/ps5_remote_e2e"
    rm -rf "$E2E_PS5" && mkdir -p "$E2E_PS5"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        -DPS5_DISCOVERY_PORT=29302 -DPS5_SESSION_PORT=29295 -DPS5_STREAM_PORT=29296 \
        -DPS5_REGIST_SETTLE_MS=10 -DPS5_WAKE_POLL_MS=80 -DPS5_WAKE_TIMEOUT_MS=3000 -DPS5_INTER_REPEAT_MS=40 \
        "$ROOT/ps5-remote/ps5_remote.c" "$LIB" -o "$E2E_PS5/ps5_remote"
    timeout 60 python3 "$ROOT/ps5-remote/test_fake_ps5.py" "$E2E_PS5/ps5_remote" "$E2E_PS5" || {
        echo "--- plugin log ---"; cat "$E2E_PS5/plugin.log"; exit 1; }
fi
if mine ps5-ava; then
    echo "[*] ps5-ava self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" -I"$ROOT/ps5-ava" \
        "$ROOT/ps5-ava/test_ps5_ava.c" "$ROOT/ps5-ava/third_party/monocypher/monocypher.c" -o "$WORK/ps5_ava_selfcheck"
    "$WORK/ps5_ava_selfcheck"
    echo "[*] ps5-ava fake PS5"
    E2E_PS5_AVA="$WORK/ps5_ava_e2e"
    rm -rf "$E2E_PS5_AVA" && mkdir -p "$E2E_PS5_AVA"
    gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" -I"$ROOT/ps5-ava" \
        "$ROOT/ps5-ava/ps5_ava.c" "$ROOT/ps5-ava/third_party/monocypher/monocypher.c" -o "$E2E_PS5_AVA/ps5_ava"
    timeout 60 python3 "$ROOT/ps5-ava/test_fake_ps5_ava.py" "$E2E_PS5_AVA/ps5_ava" "$E2E_PS5_AVA" || {
        echo "--- plugin log ---"; cat "$E2E_PS5_AVA/plugin.log"; exit 1; }
fi
build_tv template my_plugin.c test_my_plugin.py -DBURST_MS=3000
build_tv onkyo-eiscp onkyo_eiscp.c test_fake_onkyo.py
build_tv wiim wiim.c test_fake_wiim.py -DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DSTATE_POLL_MS=700 \
    -DHEARTBEAT_MS=4000 -DOFFLINE_POLL_MS=5000 -DOFFLINE_FAST_MS=1000 -DRETRY_MS=300 -DWIIM_TIMEOUT_MS=800 \
    -DSOURCE_GAP_MS=1000 -DFAIL_FAST_MS=1500 -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
build_tv eversolo eversolo.c test_fake_eversolo.py -DHUB_API_PORT=18089 -DINVENTORY_MS=1500 -DSTATE_POLL_MS=700 \
    -DINPUT_POLL_MS=5000 -DHEARTBEAT_MS=4000 -DOFFLINE_POLL_MS=1000 -DOFFLINE_FAST_MS=1000 -DRETRY_MS=300 -DIDLE_MS=1500 \
    -DWAKE_MS=6000 -DFAIL_FAST_MS=1000 -DANSWER_MS=800 -DEV_WOL_PORT=19009 '-DEV_BCAST="127.0.0.2"' \
    -include "$ROOT/scripts/slow_resolve.h" -DPLG_RESOLVE=slow_resolve
build_tv yamaha-musiccast yamaha_musiccast.c test_fake_yamaha.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DREPORT_MIN_GAP_MS=200 -DPOLL_ACTIVE_MS=30000 -DPOLL_IDLE_MS=30000 -DOFFLINE_RETRY_MS=1500
build_tv denon-avr denon_avr.c test_fake_denon.py -DHUB_API_PORT=18089 -DINVENTORY_MS=400 -DREPORT_MIN_GAP_MS=200 -DREPORT_SETTLE_MS=50 -DHTTP_POLL_ACTIVE_MS=300 -DHTTP_POLL_IDLE_MS=1000 -DCMD_ONLY_IDLE_MS=400
if mine xbox; then
    echo "[*] xbox self-check"
    gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/xbox/test_xbox.c" "$LIB" -o "$WORK/xbox_selfcheck"
    "$WORK/xbox_selfcheck"
    gcc -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" \
        -I"$ROOT/common" "$ROOT/xbox/test_xbox.c" "$LIB" -o "$WORK/xbox_selfcheck_asan"
    "$WORK/xbox_selfcheck_asan"
    echo "[*] xbox against fake consoles"
    E2E_XBOX="$WORK/xbox_e2e"
    rm -rf "$E2E_XBOX" && mkdir -p "$E2E_XBOX"
    # With the sanitizers: the consoles also send malformed packets
    gcc -g -fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Werror -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
        -include "$ROOT/xbox/test_net.h" "$ROOT/xbox/xbox.c" "$LIB" -o "$E2E_XBOX/xbox"
    timeout 120 python3 "$ROOT/xbox/test_fake_xbox.py" "$E2E_XBOX/xbox" "$E2E_XBOX"
fi
if mine hdmi-cec; then
    echo "[*] hdmi-cec against a fake HDMI-CEC bus"
    rm -rf "$WORK/hdmi_cec_e2e" && mkdir -p "$WORK/hdmi_cec_e2e"
    gcc -Wall -Werror -DHUB_API_PORT=18091 -I"$ROOT/common" "$ROOT/hdmi-cec/hdmi_cec.c" -o "$WORK/hdmi_cec"
    timeout 120 python3 "$ROOT/hdmi-cec/test_fake_cec.py" "$WORK/hdmi_cec" "$WORK/hdmi_cec_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/hdmi_cec_e2e/plugin.log"; exit 1; }
fi
if mine harmony-matter; then
    if command -v cargo >/dev/null 2>&1; then
        echo "[*] harmony-matter unit tests"
        export CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$ROOT/build/harmony-matter}"
        (cd "$ROOT/harmony-matter" && cargo test --locked --quiet && cargo build --locked --quiet)
        echo "[*] harmony-matter against a fake Hub"
        rm -rf "$WORK/harmony_matter_e2e" && mkdir -p "$WORK/harmony_matter_e2e"
        timeout 90 python3 "$ROOT/harmony-matter/test_fake_hub.py" "$CARGO_TARGET_DIR/debug/harmony-matter" "$WORK/harmony_matter_e2e" || {
            echo "--- plugin log ---"; cat "$WORK/harmony_matter_e2e/plugin.log"; exit 1; }
    elif [ -n "${CI:-}" ]; then
        echo "[!] harmony-matter: cargo is missing" >&2; exit 1
    else
        echo "[-] harmony-matter tests left out: cargo is not installed"
    fi
fi

# a plugin can be without a test (ps3: data only)
[ "$RAN" -gt 0 ] || [ "$PLUGINS" != all ] || { echo "[!] group $HOST_GROUP of $HOST_GROUPS has no test" >&2; exit 1; }
echo "[+] Host tests passed ($RAN)"
