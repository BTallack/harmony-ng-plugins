# Sony Audio (`sony-audio`)

Two-way local network control and SSDP auto-discovery for **Sony Audio Control API** devices:
- **AV Receivers:** `STR-AN1000`, `STR-AZ*` (`AZ1000ES`, `AZ3000ES`, `AZ5000ES`, `AZ7000ES`), `STR-DN*` (`DN1080`, etc.)
- **Soundbars:** `HT-A9`, `HT-A7000`, `HT-A5000`, `HT-A3000`, `HT-ST5000`, `HT-Z9F`, `HT-G700`, etc.
- **Wireless Speakers:** `SRS-ZR*`, `SRS-X*` (with ScalarWebAPI enabled)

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
