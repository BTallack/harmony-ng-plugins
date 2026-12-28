# Roon Plugin

Controls a [Roon](https://roon.app) zone over Roon's own extension API
([node-roon-api](https://github.com/RoonLabs/node-roon-api) is its reference), straight from the Hub:
no Home Assistant or other bridge needed. The zone's state, title, artist, album and time go to the Hub.

## Setup

1. Device Studio > Add Device > **Roon Zone**. Set the address of the Roon Server and the zone, then save.
2. Press **Connect**. The first time, open Roon within 50 seconds, go to **Settings > Extensions** and
   press **Enable** next to **Harmony Hub**. Its address is in the name, for a home with several Hubs.
3. The Hub then says whether it found the zone. When it did not, or the zone is still empty, it lists the
   zones that Roon has.

| Field | Default | What |
|---|---|---|
| `host` | | Address of the Roon Server. An IP address is best: a name has to be looked up within half a second |
| `port` | 9330 | |
| `zone` | | The zone's name as Roon shows it (case does not matter for A to Z), or an output or zone ID |
| `seek_step` | 10 | Seconds per seek: `SeekBack`/`SeekForward`, and each repeat of a held `Rewind`/`FastForward` |

Several devices can share the server, one for each zone; all of them must use the same address and port
(the plugin keeps one connection). When the Hub and the Roon Server are in different networks, the Hub must
be able to open TCP port 9330 of the server.

Roon gives the Hub a token when you press Enable. It stays in the plugin's data folder on the Hub and is
never written to the log. To take the access away, disable or remove the extension in Roon.

## Commands

| Command | Action |
|---|---|
| `PlayPause` `Play` `Pause` `Stop` | Transport. Live radio cannot pause: `Pause` stops it |
| `Next` `Previous` | Next or previous track |
| `SeekBack` `SeekForward` | Jump `seek_step` seconds back or forward, again on every repeat while held |
| `Rewind` `FastForward` | Tapped: Previous / Next. Held: seek `seek_step` seconds on every repeat, no skip |
| `ShuffleToggle` | Shuffle on or off |
| `RepeatToggle` | The next kind of repeat |
| `RadioToggle` | Roon Radio on or off |
| `PowerOff` | Pauses a zone that plays, for activities that end |

**There is no volume.** A zone's level in Roon can be that of an amplifier with nothing behind it to
turn it down. Put the volume keys on the device that sets the level in your room.

## How it behaves

- **One connection**, kept open, for commands and for the zones' state. When it drops, the plugin
  connects again after half a second, then after 5 s and less often, up to once a minute; a key press tries
  again within a second. The Hub is told when an outage lasts 4 s. Keys pressed meanwhile wait up to 5 s,
  then they are dropped (no burst when Roon comes back). After 2 s without a message the plugin asks Roon
  for a sign of life before it sends a key.
- **Zones.** Roon removes a zone when its player is off: the device is then not available and its commands
  are refused. In a group, both devices show what the group plays, and Roon applies a command for one to all
  of it.
- The plugin reads the Hub's device list once a minute, so a changed setting takes up to a minute to
  count, or until the next key press.
- **Sequences.** The plugin answers every command, so a sequence step with `stopOnError` stops when a
  setting is missing, Roon has not allowed the Hub, or Roon does not have the zone. A command that waits for
  the connection counts as accepted.
- Log: `/tmp/plugins/roon.log`.

## Device state

Set the device's **State source** to the plugin (`"stateSource": "plugin"`).

| Field | From |
| :--- | :--- |
| `available` | Connected, and Roon has the zone |
| `power` | `on` |
| `playing` | `playing`, `paused` or `idle` |
| `title` `artist` `album` | The three lines Roon shows (Hubs with the capability `device_state_media`) |
| `elapsed` `duration` | Seconds; live radio has none |
| `volume` `muted` `input` `app` | Always null |

## The Roon app on a screen remote

A remote with a screen can show what plays with its cover, choose a zone, move the music and browse. That is
a separate app for the remote; it asks this plugin through the Hub's `plugin.call` (Hub software that has it;
`"apps": true` in the manifest lets apps in), and the questions and answers are described at the top of [app.h](app.h).

- **The zone.** The app shows the zone of the Roon Zone device in the activity that runs. The plugin asks the
  Hub on its loopback address which activity that is (`/api/activity`) and which devices it has
  (`/api/activities`: `deviceIds`, else the devices of its start sequence). So each room can have an activity
  and a Roon Zone device of its own. Without such an activity the app shows the zone of the only Roon Zone
  device, or none when there are several.
- **Another zone** that is chosen in the app belongs to that activity's device: its commands and state follow,
  those of the other Roon Zone devices never do. The choice is not kept: `PowerOff` (the activity ends)
  pauses both zones and goes back to the device's own, as do another activity, a restart, and a zone that
  goes. Another zone can be much louder at the same setting of an amplifier.
- **Moving music** pauses both zones first and waits until Roon says so. Then the music goes, and it arrives
  paused. When Roon does not pause, nothing is moved.
- **Browsing** uses Roon's own lists and actions (playlists, albums, artists, genres, live radio). Music
  starts only with an action picked there.
- **Short answers.** The radio brings a remote 200 to 450 bytes a second, and everything else on
  it waits meanwhile. An answer has at most 440 bytes; zones and lists come in parts of up to 360. A cover is made small
  first (JPEG, quality 40) and comes in parts of 180 bytes without its header, which is always the same.
- For the lists and covers the plugin asks Roon for two more services, `browse` and `image`. Roon may ask to
  **Enable** the extension again after an update from a version without them.

## Test

`scripts/run_host_tests.sh` runs `test_fake_roon.py` against a fake Roon Server and a fake Hub:
registration, commands, seeks with a slow server, zones that go, come back and are grouped, reconnects, the
state reports, activities in two rooms, and the app's questions: choosing and moving, lists, covers.

## Licenses

`stb_image.h` and `stb_image_write.h` (github.com/nothings/stb) are public domain or MIT, as you like; the text
is at their ends. They make the covers small.
