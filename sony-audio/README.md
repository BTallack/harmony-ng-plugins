# Sony Audio (`sony-audio`)

Two-way local network control and SSDP auto-discovery for **Sony Audio Control API (ScalarWebAPI / SongPal)** devices over JSON-RPC HTTP (no authentication required on AVRs/soundbars).

## Supported Devices

> **Verified live** means tested directly on real hardware with this plugin. **Ecosystem-supported** means documented to speak Sony's local Audio Control API (`urn:schemas-sony-com:service:ScalarWebAPI:1`). **Untested / likely** means same API family — run `./bin/sony_audio --discover` and open an issue/PR with the output to confirm!

### AV Receivers
| Model | Status | Notes |
| --- | --- | --- |
| **STR-AN1000** | **Verified live** | Tested on firmware `001.491` with Theatre Hub (`4.1.9`): SSDP discovery, discrete power, volume (`0–74`), mute, sound fields, 9 inputs, live 2-way `device_state`. |
| **STR-DN1080** | Ecosystem-supported | Reference model for Sony's Audio Control API (`python-songpal`, Home Assistant, openHAB). |
| **STR-AZ1000ES / AZ3000ES / AZ5000ES / AZ7000ES** | Untested / likely | Same 2023+ Sony 8K AVR platform as `STR-AN1000` (port `10000`, multi-zone). |
| **STR-DN1070 / DN1060 / DN860** | Untested / likely | Earlier SongPal-era Sony AVRs (may use API v1.0 / alternate port via SSDP). |

### Soundbars & Home Theater Systems
| Model | Status | Notes |
| --- | --- | --- |
| **HT-ST5000** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-Z9F / HT-ZF9** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-MT500** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-CT800** | Ecosystem-supported | Community-confirmed Audio Control API (port `10000`). |
| **HT-A9 / HT-A7000 / HT-A5000 / HT-A3000** | Untested / likely | Uses `InputHDMI1..4`, `InputOptical`, `InputAirPlay`, and non-zoned `output: ""` fallback. |
| **HT-X8500 / HT-G700 / HT-S*** | Untested / likely | Only models with Wi-Fi / LAN & Audio Control API enabled expose port `10000`. |
| **HT-A9000 / HT-A8000 (BRAVIA Theater Bar 8/9)** | Needs verification | Newer BRAVIA Connect ecosystem; run `--discover` to check if `ScalarWebAPI` is exposed. |

### Wireless Speakers & Mini Systems
| Model | Status | Notes |
| --- | --- | --- |
| **SRS-ZR5** | Ecosystem-supported | Community-confirmed Audio Control API. |
| **SRS-ZR7 / SRS-HG1 / SRS-HG2 / SRS-HG10** | Untested / likely | SongPal / Music Center wireless speakers (port auto-detected via SSDP XML). |
| **SRS-X77 / SRS-X88 / SRS-X99** | Untested / likely | Earlier SongPal network speakers (may report API v1.0). |
| **CMT-SX7 / CMT-X7CD** | Untested / likely | Network mini-systems with SongPal support. |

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

## Features
- **Commands:** `PowerOn`, `PowerOff`, `PowerToggle`, `VolumeUp`, `VolumeDown`, `VolumeMute`/`Mute`, `MuteOn`, `MuteOff`, `Volume` (range slider `0–74`), discrete inputs (`InputGAME`, `InputMEDIABOX`, `InputBDDVD`, `InputSATCATV`, `InputVIDEO`, `InputAUX`, `InputSACDCD`, `InputBT`, `InputTV`, or `Input:<uri>`), and sound fields (`Sound2chStereo`, `SoundDirect`, `SoundAFD`, `SoundMultiStereo`, `SoundMovie`, `SoundDolby`, `SoundDTSX`, `SoundAudioEnhancer`, or `SoundField:<value>`).
- **Two-way `device_state` reporting:** Auto-discovers owned devices and their configured `inputs` from loopback `GET http://127.0.0.1:8089/api/inventory` on startup (and every 30 s, pruning removed devices). Maps Sony URIs (`extInput:game`, etc.) to friendly configured input names (`GAME`, etc.), polls every **2 s** while active (10 s in standby/offline), rate-limits reports to ≥1 s, and sends a 25 s heartbeat.
- **Volume clamping:** Clamps `Volume` slider values to the receiver's reported `maxVolume` (`0–74` on `STR-AN1000`).
- **Command replies:** Echoes request `id` back to `HARMONY_HUB_SOCKET` (`plugin_reply`).
- **Multi-zone:** Configure `zone` (`1` = Main Zone, `2`, `3`).
- **Read-only live probe:** `./bin/sony_audio --probe <ip> [port] [zone]`.

## Combining with an existing IR receiver device
To upgrade an existing IR receiver (keeping IR-only menu/navigation keys intact):
1. Set `"type": "Combined"`, `"transports": ["plugin", "ir"]`, `"plugin": "sony-audio"`, `"stateSource": "plugin"`, and `"config": {"host": "<AVR_IP>", "port": 10000, "zone": 1}`.
2. Point power, volume, mute, input, and sound field commands to `PLUGIN:sony-audio:<Command>` (keeping exact command names so existing activities and remote maps continue working unchanged).
3. Add `"inputs"` entries matching your receiver's input command names (e.g. `{"name": "GAME", "command": "InputGame"}`).
4. Set `"isPowerAlwaysOn": false` with `PowerOn` / `PowerOff` sequences once **Network / Bluetooth Standby** is enabled on the receiver.

## Testing
```sh
gcc -Wall -Werror -I../common sony_audio.c -o /tmp/sony_audio
python3 test_fake_sony_audio.py /tmp/sony_audio
```
