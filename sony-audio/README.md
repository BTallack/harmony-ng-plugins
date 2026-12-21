# Sony Audio (`sony-audio`)

Two-way local network control, Wake-on-LAN, and SSDP auto-discovery for **Sony Audio Control API (ScalarWebAPI / SongPal)** devices over JSON-RPC HTTP (no authentication required on AVRs/soundbars).

## Supported Devices

> **Verified live** means tested directly on real hardware with this plugin. **Ecosystem-supported** means documented to speak Sony's local Audio Control API (`urn:schemas-sony-com:service:ScalarWebAPI:1`). **Untested / likely** means same API family — run `./bin/sony_audio --discover` and open an issue/PR with the output to confirm!

### AV Receivers
| Model | Status | Notes |
| --- | --- | --- |
| **STR-AN1000** | **Verified live** | Tested on firmware `001.491` with Theatre Hub (`4.1.9`): SSDP discovery, discrete power, volume (`0–74`), mute, sound fields, 9 inputs, live 2-way `device_state`. |
| **TA-AN1000** | Ecosystem-supported | Regional/Japan hardware sibling of `STR-AN1000` (same ScalarWebAPI on port `10000`). |
| **STR-DN1080** | Ecosystem-supported | Reference model for Sony's Audio Control API (`python-songpal`, Home Assistant, openHAB). EU/Eco-standby units may drop port `10000` in deep standby — Wake-on-LAN fallback covers `PowerOn`. |
| **STR-AZ1000ES / AZ3000ES / AZ5000ES / AZ7000ES** | Untested / likely | Same 2023+ Sony 8K AVR platform as `STR-AN1000` (port `10000`, multi-zone). |
| **STR-DN1070 / DN1060 / DN1050 / DN860 / DN850** | Untested / likely | Earlier SongPal-era Sony AVRs; automatic API `v1.0` fallback (boolean status/mute and alternate output URI) included. Port auto-detected via SSDP. |
| **STR-ZA810ES** | Untested / likely | SongPal / Audio Control API ES receiver (unlike the larger CISIP-based `STR-ZA1000ES..5000ES`). |

### Soundbars & Home Theater Systems
| Model | Status | Notes |
| --- | --- | --- |
| **HT-ST5000** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-Z9F / HT-ZF9** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-MT500** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-CT800** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-NT5 / HT-XT2 / HT-XT3 / HT-RT5 / HT-ST9** | Untested / likely | SongPal-era soundbars / bases (automatic `v1.0` and empty `output` fallback). |
| **HT-A9 / HT-A7000 / HT-A5000 / HT-A3000** | Untested / likely | Uses `InputHDMI1..4`, `InputOptical`, `InputAirPlay`, and non-zoned `output: ""` fallback. |
| **HT-X8500 / HT-G700 / HT-S*** | Untested / likely | Only models with Wi-Fi / LAN & Audio Control API enabled expose port `10000`. |
| **HT-A9000 / HT-A8000 (BRAVIA Theater Bar 8/9)** | Needs verification | Newer BRAVIA Connect ecosystem; run `--discover` to check if `ScalarWebAPI` is exposed. |

### Wireless Speakers & Mini Systems
| Model | Status | Notes |
| --- | --- | --- |
| **SRS-ZR5** | Ecosystem-supported | Community-confirmed Audio Control API. |
| **SRS-ZR7 / SRS-HG1 / SRS-HG2 / SRS-HG10** | Untested / likely | SongPal / Music Center wireless speakers (port auto-detected via SSDP XML). |
| **SRS-X77 / SRS-X88 / SRS-X99** | Untested / likely | Earlier SongPal network speakers (uses API `v1.0` fallback). |
| **CMT-SX7 / CMT-X7CD** | Untested / likely | Network mini-systems with SongPal support. |

### Not Supported
- **STR-ZA1000ES / ZA1100ES / ZA2000ES / ZA2100ES / ZA3000ES / ZA3100ES / ZA5000ES** — use Sony's proprietary **CISIP** binary protocol on TCP port `33336`, not ScalarWebAPI.
- **STR-DH190 / STR-DH590 / STR-DH790** — have no Ethernet/Wi-Fi network interface (IR / Bluetooth only).

## Adding / Confirming Your Model
Run read-only discovery from the Hub (or any Linux host on the same LAN):
```sh
./bin/sony_audio --discover 3000
```
If your device responds with `model=...`, it works with `sony-audio` — share the output (with IP redacted) in a GitHub issue or PR so we can mark it **Verified live**!

## Auto-discovery
- Click **Auto-discover on LAN** in Device Studio (`start_pair` uses SSDP `urn:schemas-sony-com:service:ScalarWebAPI:1` and auto-detects the device name, model, IP, and exact API port from its XML description).
- From the shell: `./bin/sony_audio --discover [wait_ms]` prints every discovered Sony Audio device along with live power, volume/maxVolume, mute, and input.

## Receiver prerequisite
In the receiver's settings (or Sony Music Center / Home Entertainment Connect app):
- Turn **ON** **System → Network / Bluetooth Standby** so the receiver stays reachable on port `10000` for network **Power On** while in standby.
- Give the receiver a static IP / DHCP reservation.
- On EU or Eco-standby models (`STR-DN1080`, `STR-AN1000` with standby disabled), the plugin automatically learns the receiver's MAC from ARP (`mac-<host>` in plugin data) and falls back to Wake-on-LAN on `PowerOn` (or you can specify `mac` in device config).

## Features
- **Commands:** `PowerOn`, `PowerOff`, `PowerToggle`, `WakeOnLan`, `VolumeUp`, `VolumeDown`, `VolumeMute`/`Mute`, `MuteOn`, `MuteOff`, `Volume` (0–100% slider scaled onto the device's `maxVolume`, e.g. `0–74` on `STR-AN1000`), discrete inputs (`InputGAME`, `InputMEDIABOX`, `InputBDDVD`, `InputSATCATV`, `InputVIDEO`, `InputVIDEO1`, `InputVIDEO2`, `InputAUX`, `InputSACDCD`, `InputBT`, `InputTV`, `InputHDMI1..6`, `InputSource`, `InputOptical`, `InputCoax`, `InputAirPlay`, `InputCast`, `InputSpotify`, `InputUSB`, `InputPHONO`, `InputFM`, `InputAM`, `InputLINE`, or `Input:<uri>`), and sound fields (`Sound2chStereo`, `SoundDirect`, `SoundAFD`, `SoundMultiStereo`, `SoundMovie`, `SoundDolby`, `SoundDTSX`, `SoundAudioEnhancer`, `SoundMusic`, `SoundSports`, `SoundGame`, `SoundNight`, `SoundClearAudio`, or `SoundField:<value>`).
- **API `v1.0` fallback:** Automatically retries `setPowerStatus` (`true`/`false`), `getPowerStatus`, `setAudioVolume`, `setAudioMute` (`true`/`false`), `setPlayContent`, and `setSoundSettings` at `v1.0` (and empty `output` on Zone 1) when an older device rejects `v1.1`/`v1.2`.
- **Two-way `device_state` reporting:** Streams loopback `GET http://127.0.0.1:8089/api/inventory` (`HTTP/1.0`, no total response size cap, string-aware `inputs` parsing) and reports **only** devices with `"stateSource": "plugin"` (never ad-hoc command-only devices). Maps Sony URIs to configured friendly input names, polls at most one due device per tick with exponential offline backoff (`15 s` → `30 s` → `60 s`) so unreachable receivers never stall commands, strictly obeys the Hub's ≥1.1 s report rate limit, and sends a 25 s heartbeat.
- **Volume scaling:** Maps the `0–100%` `Volume` slider linearly onto the receiver's reported `maxVolume` (`0–74` on `STR-AN1000`, `0–50`/`0–100` on soundbars/speakers).
- **Command replies:** Echoes request `id` back to `HARMONY_HUB_SOCKET` (`plugin_reply`).
- **Multi-zone:** Configure `zone` (`1` = Main Zone, `2`, `3`; `InputSource` lets Zone 2/3 follow Main Zone).
- **Read-only live probe:** `./bin/sony_audio --probe <ip> [port] [zone]`.

## Combining with an existing IR receiver device
To upgrade an existing IR receiver (keeping IR-only menu/navigation keys intact):
1. Set `"type": "Combined"`, `"transports": ["plugin", "ir"]`, `"plugin": "sony-audio"`, `"stateSource": "plugin"`, and `"config": {"host": "<AVR_IP>", "port": 10000, "zone": 1}`.
2. Point power, volume, mute, input, and sound field commands to `PLUGIN:sony-audio:<Command>` (keeping exact command names so existing activities and remote maps continue working unchanged).
3. Add `"inputs"` entries matching your receiver's input command names (e.g. `{"name": "GAME", "command": "InputGame"}`).
4. Set `"isPowerAlwaysOn": false` with `PowerOn` / `PowerOff` sequences once **Network / Bluetooth Standby** is enabled on the receiver.

## Testing
```sh
gcc -Wall -Werror -Wno-stringop-truncation -I../common \
    -DHUB_API_PORT=18089 -DINV_REFRESH_MS=400 -DPOLL_ACTIVE_MS=300 -DPOLL_IDLE_MS=300 -DMIN_REPORT_GAP_MS=100 \
    sony_audio.c -o /tmp/sony_audio
python3 test_fake_sony_audio.py /tmp/sony_audio
```
