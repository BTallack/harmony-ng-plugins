# Sonos (UPnP) Plugin

Controls a Sonos speaker over its local UPnP control: SOAP over plain HTTP on port 1400, no
pairing and no cloud. Volume ramps while a remote key is held, which an HTTP device cannot do
(the Hub sends a network command once per press).

## Setup

Device Studio > Add Device > **Sonos Speaker (UPnP)**. Enter the speaker's IP address (Sonos
app: Settings > System > About My System). For a group, use the group's coordinator: transport
commands sent to another member are refused.

| Field | Default | What |
|---|---|---|
| `host` | | Speaker IP address |
| `port` | 1400 | |
| `volume_step` | 2 | Volume change per tap or press |
| `hold_step` | 2 | Volume change per repeat while the key is held (about 3 per second) |
| `seek_step` | 10 | Seconds per seek: `SeekBack`/`SeekForward`, and each repeat of a held `Rewind`/`FastForward` |

## Commands

| Command | Action |
|---|---|
| `VolumeUp` `VolumeDown` | `SetRelativeVolume`: on tap or press, then on every repeat while held |
| `SetVolume` | `SetVolume` to the command's value (0 to 100) |
| `MuteToggle` | Reads the mute state, sets the opposite |
| `MuteOn` `MuteOff` | `SetMute` |
| `PlayPause` | Pauses when playing, else plays |
| `Previous` | Restarts the track when more than 3 s of it has played, else the previous track (as the Sonos app does) |
| `SeekBack` `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind` `FastForward` | Tapped: Previous / Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `Play` `Pause` `Stop` `Next` | AVTransport actions |

Every other command acts once per button press. A held `Rewind`/`FastForward` is told from a tap
by its first repeat (300 ms), so its skip goes out when the key is released.

## How it behaves

- One request to the speaker at a time. Volume steps that arrive while one is in flight are
  summed and sent as one request, so a slow speaker lags but never overshoots.
- Seeks are summed the same way, and stop 1 s before the end of the track. A radio stream has
  no position: seeks are logged and skipped.
- A repeat that waited more than 1 s in the Hub's queue is dropped.
- A request with no answer within 2 s is logged, and the commands and volume steps waiting
  behind it are dropped (no burst when the speaker comes back).
- Log: `/tmp/plugins/sonos-upnp.log`, one line per command and per volume request.

## Test

`test_fake_sonos.py` runs the plugin against a fake Sonos (`scripts/run_host_tests.sh`).
