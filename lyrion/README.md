# Lyrion Music Server Plugin

Controls a player of [Lyrion Music Server](https://lyrion.org) (LMS, the former Logitech Media Server) straight
from the Hub: no Home Assistant or other bridge needed. What the player does goes to the Hub, with title,
artist, album and time.

## Setup

1. Device Studio > Add Device > **Lyrion Player**. Set the address of the server and the player, then save.
2. Turn the player on and press **Connect**. When the server does not have the player, or the player is still
   empty, the answer lists the players it has.

| Field | Default | What |
|---|---|---|
| `host` | | Address of the server. An IP address is best: a name has to be looked up within half a second |
| `port` | 9000 | The server's web port |
| `player` | | The player's name in Lyrion (case does not matter for A to Z), or its ID, which looks like a MAC address |
| `seek_step` | 10 | Seconds per seek: `SeekBack`/`SeekForward`, and each repeat of a held `Rewind`/`FastForward` |

Several devices can share the server, one for each player; all of them must use the same address and port
(the plugin keeps one connection). When the Hub and the server are in different networks, the Hub must be able
to open TCP port 9000 of the server. The command line port (9090) is not used.

A server with password protection does not work: the plugin cannot give a password.

## Commands

| Command | Action |
|---|---|
| `PlayPause` `Play` `Pause` `Stop` | Transport. `Play` is refused when the queue is empty |
| `Next` | Next track |
| `Previous` | The start of the track, or in its first 5 seconds the track before. Refused for a station that cannot go back |
| `SeekBack` `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind` `FastForward` | Tapped: Previous / Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `ShuffleToggle` | Off, songs, albums |
| `RepeatToggle` | Off, all, one |
| `PowerOff` | Pauses a player that plays, for activities that end. The player stays on |

**There is no volume, mute or power.** A player's level can be that of an amplifier with nothing behind it to
turn it down, and turning a player on in Lyrion can turn on what is behind it. Put those keys on the device
that sets the level in your room.

## How it behaves

- **One connection**, kept open, on which the server tells every change by itself. Commands go on short
  connections of their own, one after the other. When the connection drops, the plugin connects again after
  half a second, then after 5 s and less often, up to once a minute; a key press tries again within a second. The
  Hub is told when an outage lasts 4 s. Keys pressed meanwhile wait up to 5 s, then they are dropped.
- **Players.** One that is off can be missing from the server: the device is then not available and its commands
  are refused.
- The plugin reads the Hub's device list once a minute, so a changed setting takes up to a minute to
  count, or until the next key press.
- **Sequences.** The plugin answers every command, so a sequence step with `stopOnError` stops when a
  setting is missing or the server does not have the player. A command that waits for the connection counts as
  accepted.
- Log: `/tmp/plugins/lyrion.log`.

## Device state

Set the device's **State source** to the plugin (`"stateSource": "plugin"`).

| Field | From |
| :--- | :--- |
| `available` | Connected, and the server has the player |
| `power` | `on` |
| `playing` | `playing`, `paused` or `idle` |
| `title` `artist` `album` | Of the track; for radio the station is the album (Hubs with the capability `device_state_media`) |
| `elapsed` `duration` | Seconds; live radio has none |
| `volume` `muted` `input` `app` | Always null |

## The Lyrion app on a screen remote

A remote with a screen can show what plays with its cover, choose a player, browse and open the queue. That is a
separate app for the remote; it asks this plugin through the Hub's `plugin.call` (Hub software that has it;
`"apps": true` in the manifest lets apps in), and the questions and answers are described at the top of [app.h](app.h).

- **The player** is that of the Lyrion Player device in the activity that runs. Without such an activity it is the
  player of the only Lyrion Player device, or none when there are several.
- **Another player** that is chosen in the app belongs to that activity's device: its commands and state follow,
  those of the other devices never do. The choice is not kept: `PowerOff` (the activity ends) pauses both players
  and goes back to the device's own, as do another activity, a restart, and a player that goes.
- **Browsing**: favorites, radio, apps, playlists, albums and artists. Music starts only with Play Now, or with a
  track picked in the queue. A search, or anything else that wants typing, cannot be picked.
- **Short answers.** The radio brings a remote 200 to 450 bytes a second, and everything else on
  it waits meanwhile. An answer has at most 440 bytes; players and lists come in parts of up to 360. A cover is made small
  first and comes in parts of 180 bytes.

## Test

`scripts/run_host_tests.sh` runs `test_fake_lyrion.py` against a fake server and a fake Hub: the commands, players that
go and come back, reconnects, the state reports, activities in two rooms, and the app's questions.

## Licenses

`stb_image.h` and `stb_image_write.h` (in `../roon`, github.com/nothings/stb) are public domain or MIT, as you like;
the text is at their ends. They make the covers small.
