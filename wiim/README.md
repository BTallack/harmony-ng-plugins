# WiiM / LinkPlay Plugin

Controls WiiM streamers and speakers over their local HTTP API, without the WiiM app or any
cloud. Tested on a WiiM Sound (firmware Linkplay.5.2.838059). The other WiiM models (Mini, Pro,
Pro Plus, Amp, Amp Pro, Ultra, ...) and other LinkPlay devices (Arylic, Audio Pro, ...) speak the
same API and should work too, but are untested.

A WiiM has no infrared receiver, so the Hub cannot reach it any other way.

## Setup

Device Studio > Add Device > **WiiM / LinkPlay Streamer**. Enter the device's IP address (WiiM
Home app: the device's settings, Device Information) and press **Check**: the Hub asks the device
for its name, firmware and inputs, over HTTPS and then plain HTTP, and fills in `https` with what
answered (and `port`, when it is not the usual one). Give the device a fixed address in your router.

Set the device's state source to the plugin to see its state on the Hub (playing, volume, mute,
what is playing). The plugin reports the state of 6 devices at most; its log names any more.

| Field | Default | What |
|---|---|---|
| `host` | | IP address or host name (looked up again every 5 minutes; a lookup is given up after half a second) |
| `https` | on | WiiM firmware answers only HTTPS on port 443. Older LinkPlay devices answer plain HTTP on port 80: **Check** sets it |
| `port` | empty | Empty (or 0): 443 with HTTPS, 80 without. A port typed here is used as it is. A device saved before 0.1.3 has 443 here (the old default): when turning `https` off by hand, empty the field (or run **Check** again) |
| `max_volume` | 100 | Volume up and `SetVolume` stop at this volume (100: no limit) |
| `volume_step` | 2 | Volume change per tap or press |
| `hold_step` | 2 | Volume change per repeat while the key is held |
| `pause_on_power_off` | on | `PowerOff` pauses playback (the end of an activity) |

## Commands

| Command | Action |
|---|---|
| `VolumeUp` `VolumeDown` | Volume up or down: on tap or press, then on every repeat while held |
| `SetVolume` | Volume to the command's value (0 to 100) |
| `MuteToggle` `MuteOn` `MuteOff` | Mute |
| `PlayPause` `Play` `Pause` `Stop` `Next` `Previous` | Transport |
| `PowerOn` | Nothing: a WiiM is always on and has no standby over its API. Kept so that activities can name the device |
| `PowerOff` | `Pause` (see `pause_on_power_off`) |
| `Preset1` to `Preset12`, `Preset` | Plays a preset of the WiiM Home app (`Preset` takes the command's value, 1 to 12) |
| `InputNetwork` `InputBluetooth` `InputLineIn` `InputOptical` | Switches the input. Also offered: `InputAux` `InputCoaxial` `InputHdmi` `InputPhono` `InputUsb` `InputUsbDac` `InputLineIn2`. Use only the inputs your device has: a WiiM Sound has network, Bluetooth and Aux, answers `OK` to `InputLineIn` and `InputOptical` too, and stays where it is |
| `Input:<mode>` | Any input the API names (`wifi`, `line-in`, `auxIn`, `bluetooth`, `optical`, `co-axial`, `HDMI`, `phono`, `udisk`, `PCUSB`, ...), e.g. a command named `Input:HDMI` |
| `Raw:<command>` | Any command of the LinkPlay HTTP API, e.g. `Raw:EQLoad:Rock` or `Raw:setPlayerCmd:loopmode:2` |
| `Reboot` | Restarts the device (optional command) |

## State

A device whose state source is the plugin is read every 4 seconds (`getPlayerStatusEx`):

- `power`: `on` while the device answers. One missed read is tried again after a second; a device that misses two in a row is reported unavailable and is read again every 5 seconds for a minute, then every 30 seconds
- `playing`: `playing`, `paused` or `idle`
- `volume`, `muted`
- `app`: what is playing. The service for a stream (Spotify, TIDAL, Chromecast, AirPlay, Roon, ...), else the input (Line In, Line In 2, Aux In, Optical, Bluetooth, HDMI, ...); `Network` for another stream the device doesn't name

On a Hub that takes media fields (capability `device_state_media`, Harmony-NG 4.1.0 and later; the
plugin asks the Hub at start and logs the answer), from the same read:

- `title`, `artist`, `album`: as the device names them (the API sends the hex of their UTF-8
  bytes; plain text from firmware that sends it so). Cut to 127 bytes; control characters become
  spaces; LinkPlay's `unknown` for no title is `null`
- `elapsed`, `duration`: the position and length in seconds, for a track that has a length. Radio
  and inputs have none: `null`. The Hub counts the position on while it plays, so the plugin
  reports a position that only ran on with the next heartbeat, and a jump (a seek) at once

An older Hub gets the report without these fields, as before.

## How it works

- Requests go to `https://<host>/httpapi.asp?command=...` over TLS with the Hub's shared BearSSL.
  Every LinkPlay device carries the same certificate (CN `www.linkplay.com`), whose key is public,
  so the certificate is taken as it is and not pinned: a pin would protect nothing and would break
  when a firmware update changes the certificate.
- The connection stays open between requests (the device keeps it 5 seconds; the state read every
  4 seconds keeps it open), and the TLS session is resumed on a new connection. On a Hub, a key
  press takes about 40 ms on the open connection and about 200 ms on a new one.
- The API has no relative volume step: the plugin sends the new volume (`vol:N`) from the volume it
  read last, and reads it again before the first step of a press when it is older than 3 seconds
  (the app or another remote may have changed it).
- Source switches (presets and inputs) are spaced 3 seconds apart. Several in a row (four presets,
  then Bluetooth, within a few seconds) left a WiiM Sound unable to start anything, from its own
  remote and screen too, until it was restarted. A switch within 3 seconds of the last one waits
  until then, and a newer one replaces it: `Preset1`, `Preset2`, `Preset3` pressed quickly play
  preset 1, then preset 3. The same switch again is dropped (unless the device refused it: then it
  waits like any other, as a retry), and `Pause`, `Stop` or `PowerOff` drop a waiting one. A waiting switch is answered `ok` at once: the reply means the plugin
  accepted it, not that the device switched. When it is dropped or the device refuses it later,
  only the plugin's log says so.
- A device that could not be reached in the last 3 seconds is answered `offline` at once, instead
  of each key waiting out another connection attempt (up to 1.5 seconds, during which the plugin
  takes no other key). The state read keeps trying, and the first connection that works ends this.
- On a Hub the plugin uses about 0.9 MB of memory and 0.2 % CPU with one device.

## Not covered

- Discovery: the device is found by its address (mDNS `_linkplay._tcp` is not read).
- Grouping (multiroom), repeat and shuffle: the LinkPlay documents disagree on `loopmode`; use
  `Raw:setPlayerCmd:loopmode:<n>` after checking the values on your device.
- Cover art: the Hub has no field for it yet (`getMetaInfo` gives its address, `albumArtURI`).

## Tests

`test_fake_wiim.py` runs the plugin against a fake WiiM (the API over TLS, kept alive) and a fake
Hub (device list, status and state socket); `scripts/run_host_tests.sh` builds and runs it.
