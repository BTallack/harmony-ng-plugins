# Denon / Marantz AV Receiver (`denon-avr`)

Two-way local network control, Wake-on-LAN, and SSDP auto-discovery for **Denon** and **Marantz** AV receivers (2012–2026) over persistent Telnet (TCP port `23`) with transparent HTTP XML fallback (port `8080` / `80`).

## Supported Models
> **Fake-device E2E tested** (not yet verified on physical Denon/Marantz hardware — run `./bin/denon_avr --discover 3000` or `--probe <ip>` and open an issue with the output to confirm your model!).

- **Denon:** `AVR-S` series (`S540BT`..`S970H` with LAN), `AVR-X` series (`X1000`..`X8500HA`), `AVC-X` series (`X3700H`..`A1H`), `DRA-800H` / `DRA-900H`
- **Marantz:** `NR` series (`NR1504`..`NR1711`), `SR` series (`SR5008`..`SR8015`), `Cinema` series (`Cinema 70s`..`Cinema 30`), `AV` processors (`AV7702`..`AV10`)

## Receiver Prerequisite
- Enable **Network → Network Control → Always On** so the receiver stays reachable in standby for network `PowerOn`.
- **Single Telnet slot:** Denon/Marantz receivers accept only **one concurrent Telnet client** on port `23`. Running `denon-avr` in default (`auto`) mode will occupy that slot and lock out Home Assistant's `denonavr` integration or raw TCP tools on port `23`. If you share the receiver with another integration, set `"transport": "http"` in device config so `denon-avr` uses only the HTTP XML API (`8080` / `80`) and leaves Telnet free.

## Features
- **Push-based live `device_state`:** Streams loopback `GET /api/inventory` (`HTTP/1.0`, no total response size cap, string-aware `inputs` parsing), reports **only** devices with `"stateSource": "plugin"` (never ad-hoc command-only devices), and delivers instant Telnet updates (`PW`, `ZM`, `Z2`, `Z3`, `MV`, `MVMAX`, `MU`, `SI`, `MS`) including half-dB volume resolution (`MV455` = `45.5`) while respecting the Hub's ≥1.1 s rate limit.
- **Safe multi-zone power:** Zone 1 `PowerOn` sends `ZMON` and `PowerOff` sends `ZMOFF`, affecting only the Main Zone and leaving Zone 2/3 in their current state. Use `SystemStandby` (`PWSTANDBY`) to power off all zones, and optional `Zone2On`/`Zone2Off`/`Zone3On`/`Zone3Off` commands (or separate `zone: 2`/`3` devices) for independent zone power control.
- **Proportional `0–100%` volume slider:** Maps `0–100%` linearly onto `0..(MVMAX/10)` (e.g. `50%` → `MV40` when `MVMAX 80`).
- **HTTP XML fallback:** Automatic fallback to port `8080` (2016+) and port `80` (2012–2015) with offline backoff when Telnet is refused or `"transport": "http"` is set.
- **Multi-zone:** `zone` = `1` (Main), `2`, or `3`.
- **Wake-on-LAN:** Auto-learns MAC from ARP (`mac-<host>`) and wakes unreachable receivers on `PowerOn` (or explicit `WakeOnLan`).
- **Auto-discovery & probing:**
  - `./bin/denon_avr --discover [wait_ms]`
  - `./bin/denon_avr --probe <ip> [port] [zone]`
- **Inputs & commands:** Power, volume slider (`0–98` clamped to `MVMAX`), mute/toggle, 20+ inputs (`InputTV`, `InputBluRay`, `InputCable`, `InputGame`, `InputMediaPlayer`, `InputHEOS`, `Input:<CODE>`), sound modes (`SoundMovie`, `SoundPureDirect`, `SoundMode:<CODE>`), Quick/Smart Select, Eco, Dynamic EQ, menu navigation, and `Raw:<CMD>`.

## Testing
```sh
gcc -Wall -Werror -Wno-stringop-truncation -DDENON_AVR_TEST -I../common test_denon_avr.c -o /tmp/denon_selfcheck
/tmp/denon_selfcheck
gcc -Wall -Werror -Wno-stringop-truncation -I../common -DHUB_API_PORT=18089 denon_avr.c -o /tmp/denon_avr
python3 test_fake_denon.py /tmp/denon_avr
```
