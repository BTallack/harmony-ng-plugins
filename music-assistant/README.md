# Music Assistant Plugin

Controls any [Music Assistant](https://www.music-assistant.io) player over the server's own
WebSocket API: no Home Assistant needed. Volume ramps while a remote key is held, and Play goes on
where the music stopped, also long after Music Assistant let go of a paused speaker (it does so
after 30 seconds by default).

Tested against Music Assistant 2.11.

## Setup

1. In Music Assistant, open your profile and create a **long-lived access token**. A separate user
   with access to only the players the Hub controls is the safest choice.
2. Device Studio > Add Device > **Music Assistant Player**. Set the server's address, the token
   and the player, then save.
3. Press **Check connection**: the Hub signs in and looks for the player of every Music Assistant
   device you saved.

| Field | Default | What |
|---|---|---|
| `host` | | Address of the Music Assistant server. An IP address is best: a name has to be looked up within half a second |
| `port` | 8095 | |
| `token` | | Long-lived access token |
| `player` | | The player's name as Music Assistant shows it (case does not matter), or its player ID |
| `group_volume` | off | Volume and mute act on the whole group instead of this player |
| `max_volume` | 100 | Volume up and `SetVolume` stop at this volume (100: no limit) |
| `volume_step` | 2 | Volume change per tap or press |
| `hold_step` | 2 | Volume change per repeat while the key is held (about 3 per second) |
| `seek_step` | 10 | Seconds per seek: `SeekBack`/`SeekForward`, and each repeat of a held `Rewind`/`FastForward` |

Two players with the same name: use the player ID. Several devices can share the server; all of
them must use the same address, port and token (the plugin keeps one connection).

### About the token

- The Hub stores it with the device's settings. Anyone who can read the Hub's device list
  (`GET /api/inventory`, `GET /api/devices`) or a backup can read it: turn on the Hub's
  authentication. The plugin never writes it to its log.
- The connection to the server is not encrypted, so keep both on a network you trust.
- A long-lived token lasts a year. When it runs out, the log and **Check connection** say that
  Music Assistant refused the token: create a new one and put it in the device's settings.

## Commands

| Command | Action |
|---|---|
| `VolumeUp` `VolumeDown` | Volume up or down: on tap or press, then on every repeat while held |
| `SetVolume` | Volume to the command's value (0 to 100) |
| `MuteToggle` `MuteOn` `MuteOff` | Mute |
| `PlayPause` `Play` `Pause` `Stop` | Transport |
| `PowerOff` | Pauses a player that plays, for activities that end |
| `Next` `Previous` | Next or previous track |
| `SeekBack` `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind` `FastForward` | Tapped: Previous / Next. Held: seek `seek_step` seconds on every repeat, no skip |

A held `Rewind`/`FastForward` is told from a tap by its first repeat (300 ms), so its skip goes
out when the key is released.

## How it behaves

- **One connection**, kept open, for commands and for the players' state. When it drops, the
  plugin connects again after half a second, then after 5 s and less often, up to once a minute; a
  key press tries again within a second. The Hub is told when an outage lasts 4 s. Keys
  pressed meanwhile wait up to 5 s, then they are dropped (no burst when the server comes back). After 2 s without a message the plugin asks the server for a sign of life
  before it sends a key, so a connection that died silently (the Hub moved from Wi-Fi to Ethernet)
  costs about 2 s, not the key. A refused token is not tried again until the settings change or **Check
  connection** is pressed.
- **Volume** steps move a target; one volume command is on its way at a time and the newest target
  goes next, so a slow speaker lags but never overshoots. Seeks are summed the same way.
- **Groups.** Music Assistant sends play, pause, skip and seek for a grouped player to its group.
- The plugin reads the Hub's device list once a minute to know which server to connect to, so a
  changed setting takes up to a minute to count, or until the next key press.
- **Sequences.** The plugin answers every command, so a sequence step with `stopOnError` stops when
  a setting is missing, the token was refused, the player is not known, too many commands wait, or
  the command is unknown. A command that waits for the connection counts as accepted.
- Log: `/tmp/plugins/music-assistant.log`.

## Device state

Set the device's **State source** to the plugin (`"stateSource": "plugin"`) and the plugin reports
it to the Hub as Music Assistant sends it, at most about once a second.

| Field | From |
| :--- | :--- |
| `available` | Connected, and the player is available |
| `power` | `on` or `off`; a player without power control is `on` |
| `playing` | `playing`, `paused` or `idle`. A pause becomes `idle` when Music Assistant lets go of the speaker; Play still resumes |
| `volume`, `muted` | The player, or the whole group with `group_volume` |
| `title`, `artist`, `album` | What plays or is paused, at most 127 bytes each; null when idle. Sent to firmware 4.1 or later |
| `elapsed`, `duration` | Position and length in seconds, also from 4.1 on; `duration` is null for a radio station |
| `input`, `app` | Always null |

The position is wrong by as much as the Hub's clock is ahead of the server's. With many devices and long titles
a report can run out of room: then titles are left out, never a device's volume or power.

## Test

`scripts/run_host_tests.sh` runs `test_fake_ma.py` against a fake Music Assistant and a fake Hub:
sign-in, commands, ramps with a slow server, reconnects, a refused token, and the state reports.
