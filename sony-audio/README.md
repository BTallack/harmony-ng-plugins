# Sony Audio Receiver (`sony-audio`)

Two-way local network control for Sony AV receivers (`STR-AN1000`, `STR-AZ*`, `STR-DN*`) using Sony's **Audio Control API** (JSON-RPC over HTTP, default TCP port **`10000`**, no authentication required).

## Receiver prerequisite
In the receiver's settings (or Sony Music Center / Home Entertainment Connect app):
- Turn **ON** **System → Network / Bluetooth Standby** so the receiver stays reachable on port `10000` for network **Power On** while in standby.
- Give the receiver a static IP / DHCP reservation.

## Features
- **Commands:** `PowerOn`, `PowerOff`, `PowerToggle`, `VolumeUp`, `VolumeDown`, `VolumeMute`/`Mute`, `MuteOn`, `MuteOff`, `Volume` (range slider `0–74`), discrete inputs (`InputGAME`, `InputMEDIABOX`, `InputBDDVD`, `InputSATCATV`, `InputVIDEO`, `InputAUX`, `InputSACDCD`, `InputBT`, `InputTV`, or `Input:<uri>`), and sound fields (`Sound2chStereo`, `SoundDirect`, `SoundAFD`, `SoundMultiStereo`, `SoundMovie`, `SoundDolby`, `SoundDTSX`, `SoundAudioEnhancer`, or `SoundField:<value>`).
- **Two-way `device_state` reporting:** Reports `available`, `power`, `input`, normalized `volume` (`0.0–1.0`), and `muted` back to `HARMONY_HUB_SOCKET` immediately after commands, on state change (5 s poll, ≥1 s rate limit), and on a 25 s heartbeat.
- **Command replies:** Echoes request `id` back to `HARMONY_HUB_SOCKET` (`plugin_reply`).
- **Multi-zone:** Configure `zone` (`1` = Main Zone, `2`, `3`).
- **Read-only live probe:** `./bin/sony_audio --probe <ip> [port] [zone]`.

## Testing
```sh
gcc -Wall -Werror -I../common sony_audio.c -o /tmp/sony_audio
python3 test_fake_sony_audio.py /tmp/sony_audio
```
