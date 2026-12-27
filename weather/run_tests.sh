#!/bin/sh
# run_tests.sh <work dir>: builds the plugin with memory checks and short times, and runs the three
# parts of test_fake_weather.py side by side
cd "$(dirname "$0")/.." || exit 1
W=$1
port=18091
pids=
mkdir -p "$W"
for part in numbers trouble places; do
    fetch=1500
    [ $part = places ] && fetch=60000
    gcc -g -O1 -fsanitize=address,undefined -Wall -Wextra -Werror -Wno-stringop-truncation -Icommon -DHUB_API_PORT=$port \
        -DINVENTORY_MS=700 -DFETCH_MS=$fetch -DRETRY_MIN_MS=100 -DREFRESH_MS=600 -DKEEP_MS=4000 -DHEARTBEAT_MS=1500 \
        weather/weather.c -o "$W/weather-$part" || exit 1
    rm -rf "$W/$part"
    timeout 100 python3 weather/test_fake_weather.py "$W/weather-$part" "$W/$part" $part $port > "$W/$part.txt" 2>&1 &
    pids="$pids $!"
    port=$((port + 10))
done
bad=0
for p in $pids; do wait "$p" || bad=1; done
cat "$W/numbers.txt" "$W/trouble.txt" "$W/places.txt"
grep -h -E 'ERROR|runtime error' "$W"/*/plugin.log && bad=1
exit $bad
