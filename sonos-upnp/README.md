# Sonos (UPnP) Plugin

Controls Sonos speakers (S1 and S2) over their local UPnP control: SOAP over plain HTTP on port
1400, no account and no cloud. Volume ramps while a remote key is held, which an HTTP device
cannot do (the Hub sends a network command once per press), and every command goes to the
speaker of the group that has to act on it.

## Setup

Device Studio > Add Device > **Sonos Speaker**, or From template > **Sonos speaker** with the
plugin ticked. Set **IP Address or Room** to either:

- the room's name as the Sonos app shows it (`Living Room`; case does not matter). Press **Find
  speakers** to list the rooms the Hub can see; or
- the speaker's IP address (Sonos app: Settings > System > About My System). Use this when the
  speakers are on another network or VLAN than the Hub: discovery (SSDP multicast) does not
  cross networks, but everything else works as long as the Hub can reach port 1400.

With both a Sonos S1 and an S2 system at home, use IP addresses: each system lists only its own
rooms, so a room name may be looked for in the wrong one.

A host name the Hub can resolve also works; it is used as it is, without the group layout.
Its lookup gets half a second. When that fails, the last known address is used; with none, the next
command after 5 s looks it up again.

| Field | Default | What |
|---|---|---|
| `host` | | IP address, room name or host name |
| `port` | 1400 | |
| `group_volume` | off | Volume and mute act on the whole group (as the group slider in the Sonos app) instead of this room |
| `max_volume` | 100 | Volume up and `SetVolume` stop at this volume (100: no limit) |
| `default_volume` | 20 | The volume `DefaultVolume` sets (0 to 100) |
| `volume_step` | 2 | Volume change per tap or press |
| `hold_step` | 2 | Volume change per repeat while the key is held (about 3 per second) |
| `seek_step` | 10 | Seconds per seek: `SeekBack`/`SeekForward`, and each repeat of a held `Rewind`/`FastForward` |

## Commands

| Command | Action |
|---|---|
| `VolumeUp` `VolumeDown` | Volume up or down: on tap or press, then on every repeat while held |
| `SetVolume` | Volume to the command's value (0 to 100) |
| `DefaultVolume` | Volume to the device's `default_volume` setting, for a button or an activity that cannot send a value (stops at `max_volume`) |
| `MuteToggle` `MuteOn` `MuteOff` | Mute |
| `PlayPause` | Pauses when playing, else plays |
| `Play` `Pause` `Stop` `Next` | Transport. `Pause` on a source that cannot pause (most radio) stops it instead |
| `PowerOff` | Same as `Pause`, for activities that end (a Sonos has no power off) |
| `Previous` | Restarts the track when more than 3 s of it has played, else the previous track (as the Sonos app does) |
| `SeekBack` `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind` `FastForward` | Tapped: Previous / Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `Favorite1` to `Favorite9`, `Favorite` | Plays a My Sonos favourite by its place in the list (`Favorite` takes the command's value, 1 to 99). Stations start at once; playlists and albums replace the queue and play from its start |
| `Favorite:<name>` | Plays the favourite of that name (add a command named for example `Favorite:Morning Jazz`) |
| `LineIn` | Plays this speaker's line-in (Connect, Port, Five, Play:5 gen 1) |
| `TV` | Plays this speaker's TV input (Arc, Beam, Ray, Playbar, Playbase, Amp) |
| `Join:<room>` | This room joins the group playing in `<room>` (a command named for example `Join:Kitchen`) |
| `Leave` | This room leaves its group and plays on its own |
| `GroupAll` | Every room joins this room's group. A room that does not answer is skipped |
| `ShuffleToggle` | Shuffle on or off, repeat as it was |
| `RepeatToggle` | Repeat off, all, one, off |
| `CrossfadeToggle` | Crossfade on or off |
| `SleepTimer` | Sleep timer of the command's value in minutes, up to 1439 (0 turns it off) |
| `SleepTimerCycle` | Sleep timer off, 15, 30, 60, 90 minutes, off, from the time left |
| `BassUp` `BassDown` `TrebleUp` `TrebleDown` | One step, -10 to 10 |
| `SetBass` `SetTreble` | To the command's value, -10 to 10 |
| `LoudnessToggle` | Loudness on or off |
| `NightModeToggle` `SpeechEnhanceToggle` | Night sound and speech enhancement (home theatre speakers) |
| `SubLevelUp` `SubLevelDown` | Sub level, -15 to 15 (with a Sub) |

`VolumeUp`, `VolumeDown`, the seeks and a held `Rewind`/`FastForward` repeat while the key is
held. Every other command acts once per button press. A held `Rewind`/`FastForward` is told from a
tap by its first repeat (300 ms), so its skip goes out when the key is released. A command a
speaker does not have (night mode on a Connect) is logged and skipped.

## How it behaves

- **Groups.** The plugin reads the household's group layout (cached 30 s). Play, pause, skip,
  seek, favourites, inputs, play modes and the sleep timer go to the group's coordinator, as
  Sonos requires; volume, mute and sound go to the room's own speaker (or the whole group with
  `group_volume`). When a coordinator refuses a command because the groups changed, the layout
  is read again and the command sent once more.
- **Speakers that move.** A speaker set by IP address that gets a new address from DHCP is found
  again by its ID through discovery (same network only). A room name never needs updating.
- **No layout.** When the layout cannot be read, commands go to the configured address as they
  are; favourites that need the queue, inputs and grouping are then logged and skipped.
- One request to a speaker at a time. Volume steps that arrive while one is in flight are
  summed and sent as one request, so a slow speaker lags but never overshoots. Seeks are summed
  the same way, and stop 1 s before the end of the track. A radio stream has no position:
  seeks are logged and skipped.
- A newer command overrides steps that still wait: `SetVolume` drops the volume steps pressed before
  it, and a skip, `Stop`, a favourite, an input, `Join:` or `Leave` drops the seeks.
- A playlist can take a few seconds to add to the queue. Keys wait for it; volume and seek steps that
  waited more than 3 s are dropped.
- A repeat that waited more than 1 s in the Hub's queue is dropped.
- A request with no answer within 2 s is logged, and the commands and volume steps waiting for
  that speaker are dropped (no burst when it comes back). Other speakers' commands go on.
- **Sequences.** The plugin answers every command, so a sequence step with `stopOnError` stops when
  the speaker's address is missing, the command is unknown, too many commands wait, or the speaker
  was away the last time it was asked and still does not answer. Otherwise the answer is that the
  command was accepted, before the speaker has carried it out.
- `max_volume` is checked against the volume the plugin last saw; a volume raised past it
  elsewhere is set back to it on the next volume up.
- Nothing is stored on the Hub. Log: `/tmp/plugins/sonos-upnp.log`, one line per command.

## Device state

Set the device's **State source** to the plugin (`"stateSource": "plugin"`) and the plugin reports
it to the Hub, which shows it in `GET /api/device-state`, its events and MQTT. It is off by default:
a device without it is never polled. Needs firmware with the `plugin_state` capability.

| Field | From |
| :--- | :--- |
| `available` | The speaker answers. Two reads in a row without an answer make it false |
| `power` | `on` while it answers (a Sonos has no off), else `unknown` |
| `playing` | `playing`, `paused` or `idle`, of the speaker's group |
| `volume`, `muted` | The speaker, or the whole group with `group_volume` |
| `app` | `Line-In`, `TV`, `AirPlay`, `Music Library`, `Radio` or the music service; null when not known |
| `input` | Always null |
| `title`, `artist`, `album` | Optional (`device_state_media`, [harmony-ng#944](https://github.com/Harmony-NG/harmony-ng/pull/944)): `GetPositionInfo` `TrackMetaData` (`dc:title`, `dc:creator` / `upnp:artist`, `upnp:album`); radio `r:streamContent` (`Artist - Title` or pipe-delimited `TITLE`/`ARTIST`/`ALBUM`) with station name from `CurrentURIMetaData` as fallback when distinct from `app`; null for untitled `TV` / `Line-In` / `AirPlay` (shown in `app`), idle, offline or unknown. Sanitised with `hub_media_text()` (UTF-8 validated, broken sequences and C0/C1 controls replaced with spaces, truncated to 127 bytes on a character boundary) |
| `elapsed`, `duration` | Optional (`device_state_media`): `RelTime` / `TrackDuration` from `GetPositionInfo` for timed tracks (null when idle, offline, or untimed such as live radio). Position is tracked in milliseconds and advanced to report time, cut to seconds once via `hub_state_add_media()` |

Each device is read every 10 s, and again 0.7 s after a key. A key never waits for a read: it
interrupts it. Changes (including track changes and seeks greater than 2 s) share a single report
schedule of at most once every 2 s across all speakers, with a 25 s heartbeat. The plugin reads
the Hub's device list once a minute, so a changed State source takes up to a minute to count.
At start, the plugin queries `GET /api/status` (loopback) via `hub_capability("device_state_media")`
and sends the five media fields only on Hubs that advertise it (4.1.0 and later); older Hubs keep
the original report unchanged, so `min_harmony_version` stays `4.0.0`.

## Test

`scripts/run_host_tests.sh` runs `test_sonos_upnp.c` (a host name whose lookup fails),
`test_fake_sonos.py` (one fake speaker: ramps, toggles, seeks, timeouts, replies),
`test_household.py` (a fake household of four speakers in two groups with a stereo pair: discovery,
room names, coordinator routing, favourites, grouping, play modes, sound, a coordinator that
changed, a speaker that moved, and Find speakers), `test_state.py` (a fake Hub and two speakers:
the state reports, and keys during a slow read), and `test_now_playing.py` (media metadata on
`device_state`, large >12 KB DIDL-Lite parsing, UTF-8/control sanitising, radio streams, offline
clearing, and multi-speaker rate limiting).
