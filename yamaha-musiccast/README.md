# Yamaha MusicCast (`yamaha-musiccast`)

Two-way local network control, native UDP push events, Wake-on-LAN, and SSDP auto-discovery for **Yamaha MusicCast** receivers, soundbars, and speakers (2015–2026) over the Yamaha Extended Control (YXC) JSON REST API.

## Supported Models
> **Fake-device E2E tested** (not yet verified on physical Yamaha MusicCast hardware — run `./bin/yamaha_musiccast --discover 3000` or `--probe <ip>` and open an issue with the output to confirm your model!).

- **AV Receivers:** `RX-V481`..`RX-V685`, `RX-V4A`/`RX-V6A`, `RX-A` Aventage (`RX-A660`..`RX-A8A`), `TSR-700`/`TSR-7850`
- **Stereo / Wireless Amplifiers & Speakers:** `WXA-50`, `WXC-50`, `R-N` series, `MusicCast 20/50`, `YSP`/`YAS` MusicCast soundbars

## Features
- **Native UDP push events:** Advertises an ephemeral UDP port via `X-AppName: MusicCast/1.0` and `X-AppPort` headers (renewed every 5 minutes) for instant `device_state` updates with zero aggressive polling; slow fallback poll covers networks blocking inbound UDP.
- **Dynamic volume scaling:** Maps the `0–100%` `Volume` slider linearly onto `max_volume` read from `getStatus` (`161` on AVRs, `60` on soundbars) and normalizes reported volume to `0.0..1.0`.
- **NetUSB playback state:** Reports `"playing": "playing"|"paused"|"idle"` (`stop` maps to `"idle"` per Hub `device_state.c`) on `spotify`, `airplay`, `net_radio`, `server`, `usb`, `tidal`, `deezer`, `qobuz`, `pandora`, and `bluetooth`.
- **Two-way `device_state` hardening:** Streams loopback `GET /api/inventory` (`HTTP/1.0`, no total response size cap, string-aware `inputs` parsing), reports **only** devices with `"stateSource": "plugin"`, backs off on offline receivers (`15 s` → `30 s` → `60 s`), re-resolves hostnames to match UDP push source IPs, and strictly obeys the Hub's ≥1.1 s rate limit.
- **Multi-zone:** Supports `main`, `zone2`, `zone3`, `zone4` (also accepts `1`..`4`).
- **Wake-on-LAN:** Auto-learns MAC from ARP (`mac-<host>`) and falls back to WoL on `PowerOn` when unreachable (plus explicit `WakeOnLan`).
- **Auto-discovery & probing:**
  - `./bin/yamaha_musiccast --discover [wait_ms]`
  - `./bin/yamaha_musiccast --probe <ip> [port] [zone]`
- **Inputs, DSP & Scenes:** `InputHDMI1..7`, `InputAV1..6`, `InputAudio1..4`, `InputTV`, `InputOptical1..2`, `InputCoaxial1..2`, `InputSpotify`, `InputAirPlay`, `InputNetRadio`, `InputMainSync`, `Input:<id>`, `SoundStraight`, `SoundSurrDecoder`, `Sound2chStereo`, `Sound7chStereo`, `DirectOn/Off`, `PureDirectOn/Off`, `EnhancerOn/Off`, `ExtraBassOn/Off`, `Scene1..4`, and NetUSB transport controls.

## Testing
```sh
gcc -Wall -Werror -Wno-stringop-truncation -DYAMAHA_MUSICCAST_TEST -I../common test_yamaha_musiccast.c -o /tmp/yamaha_selfcheck
/tmp/yamaha_selfcheck
gcc -Wall -Werror -Wno-stringop-truncation -I../common -DHUB_API_PORT=18089 -DINV_REFRESH_MS=400 -DREPORT_MIN_GAP_MS=100 -DPOLL_ACTIVE_MS=30000 -DPOLL_IDLE_MS=30000 yamaha_musiccast.c -o /tmp/yamaha_musiccast
python3 test_fake_yamaha.py /tmp/yamaha_musiccast
```
