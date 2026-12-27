# Eversolo Plugin

Controls Eversolo streamers over their local HTTP API on port 9529, without the Eversolo app or any
cloud. Tested on a DMP-A6 and a DMP-A10 (firmware 1.6.40) and a DMP-A8 Gen 2 (firmware 1.2.15). Other
models are untested.

## Setup

Turn the Eversolo on. Then Device Studio > Add Device > **Eversolo Streamer**, enter its IP address and
press **Check**: the Hub reads the device's name, firmware and inputs, and fills in the MAC address that
`PowerOn` needs. Give the device a fixed address in your router.

Set the device's state source to the plugin to see its state on the Hub (playing, volume, mute, input).
The plugin reports the state of 6 devices at most; its log names any more.

| Field | Default | What |
|---|---|---|
| `host` | | IP address or host name (looked up again every 5 minutes) |
| `mac` | | The device's MAC address for `PowerOn`. **Check** fills it in. When it is empty, the plugin uses the one it learned the last time it read the device's state |
| `max_volume` | 100 | `VolumeUp` stops at this volume, in percent of the device's range (100: no limit). See [Volume](#volume) |
| `port` | 9529 | The port of the API |

## Commands

| Command | Action |
|---|---|
| `PowerOn` | Wake-on-LAN, as a broadcast and to the device's own address. The device takes 15 to 40 seconds to start |
| `PowerOff` | Turns the device off |
| `VolumeUp` `VolumeDown` | The device's own volume keys: on tap or press, then on every repeat while held |
| `MuteToggle` `MuteOn` `MuteOff` | Mute. `MuteToggle` reads the device first, then sets the other state |
| `PlayPause` `Play` `Pause` `Next` `Previous` | Transport. `Play` and `Pause` read the device first and send nothing when it already plays or is paused. Between two tracks they wait for the next one, 3 seconds at most, and are dropped if an external input is chosen meanwhile |
| `InputInternal` `InputBluetooth` `InputUsb` `InputOptical` `InputCoax` `InputArc` | Switches the input |
| `InputOptical2` `InputCoax2` `InputRca` `InputRca2` `InputXlr` | Inputs of the larger models (optional commands) |
| `Input:<name>` | Any input by its name on the device, also one you renamed, or by its tag: `Input:Turntable`, `Input:SPDIF1`. A tag goes before a name |
| `ScreenOn` `ScreenOff` | The device's screen |
| `DirectionUp` `DirectionDown` `DirectionLeft` `DirectionRight` `Select` `Back` `Home` `Menu` `Info` | Navigation keys (optional commands). The arrows repeat while held |
| `Reboot` | Restarts the device (optional command) |

`PowerOn` across networks (the Hub and the Eversolo in different VLANs): the firewall must let the Hub send
UDP port 9 to the device's address, besides TCP port 9529 for everything else. The router also needs a
fixed ARP entry for the device, because it forgets the address of a device that is off.

The plugin reads the list of inputs from the device, because the same input has another position on
another model. An input the device does not have is refused.

An input chosen within a minute of `PowerOn` waits for the device to start, so an activity can hold
`PowerOn` and an input without a delay between them. The last one chosen is used.

## Volume

- The plugin sends the volume keys only. It has no command that sets a volume, so no wrong value can
  jump to full level.
- A volume that is locked on the device (a fixed output level) gets no volume key, and the reply says so.
- With `max_volume` below 100 the plugin reads the volume before every step up, also while the key is
  held. It sends nothing at or over the maximum, or when the volume is not known. The size of a step is
  the device's own setting, so the last step can end above the maximum by less than one step. It
  limits this plugin's key only, not the knob, the app or the infrared remote.

## State

A device whose state source is the plugin is read every 4 seconds:

- `power`: `on` while the device answers. An Eversolo that is off does not answer, the same as one
  without a network, so it is reported unavailable, not `off`. It is then read every 5 seconds for a
  minute and every 30 seconds after that
- `playing`: `playing`, `paused` or `idle`. The device is idle for a second or two between tracks, so
  idle is reported after 3 seconds. Not known while an external input is selected
- `volume` (percent of the device's range), `muted`
- `app`: for the internal player what the device names as the source, otherwise the name of the input

## How it works

- Every request is a connection of its own: the device answers without headers and closes it.
- The device answers HTTP 200 to a command it does not know, with the error in its JSON. The plugin
  reads that and reports a failure.
- After a mute or an input switch the plugin reads the device again, and sends the command once more when
  nothing changed. No other command is ever sent twice.
- A device that is off holds up the other keys for half a second at most, and a key to it within the
  next 3 seconds is answered `offline` at once.

## Not covered

- Outputs: switching from a fixed to a variable output can change the level by a lot.
- Seeking, setting a volume, the title and artist of the track.
- Finding the device on the network: it is found by its address.
- Zidoo players have a similar API and are untested.

## Tests

`test_fake_eversolo.py` runs the plugin against a fake Eversolo and a fake Hub (device list, state
socket, Wake-on-LAN); `scripts/run_host_tests.sh` builds and runs it.
