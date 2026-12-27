# Sky Q

Controls a Sky Q receiver (Sky Deutschland / UK) on the local network, no cloud, no pairing code.

- Keys: TCP port **49160** (handshake, then a key-down and a key-up frame per key; codes from
  [pyskyqremote](https://github.com/RogerSelwyn/skyq_remote)).
- State: `GET http://<ip>:9006/as/system/information`, field `activeStandby` (1.5 s timeout).
- Check (the pairing button): reads the state and runs the remote port's handshake, no key sent.

## Config

| Field | Default | |
|---|---|---|
| `host` | – | IP address of the box (give it a fixed DHCP lease) |
| `port` | 49160 | remote port |
| `rest_port` | 9006 | status port |

## Power

| Command | Sends the power key when |
|---|---|
| `PowerOn` | `activeStandby` is `true` |
| `PowerOff` | `activeStandby` is `false` |
| `PowerToggle` / `power` | always |

Offline (no answer on 9006): nothing is sent, the reply says `offline`. Every device of this plugin whose
state source is the plugin (from the Hub's device list, read at start and every minute; on a Hub
without that list: every device seen in a command) is checked every 10 s and reported to the Hub as a
state datagram (docs/API.md 13.4): `power` `on` / `off`, an offline box `available: false` with
`power` `unknown`; changes coalesced over 2 s, a heartbeat every 25 s. A check gives way to the
Hub: it is dropped as soon as a command arrives, so a box that does not answer never delays keys. For the Hub to use it, set
the device's state source to the plugin. `Status` answers `on` / `off` / `offline` on request.

## Keys

`power`, `home`, `sky`, `up`/`down`/`left`/`right` (also `DirectionUp` …), `select`, `backup`,
`dismiss`, `play`, `pause`, `stop`, `record`, `fastforward`, `rewind`, `tvguide`, `channelup`,
`channeldown`, `red`, `green`, `yellow`, `blue`, `0`–`9`, `i`, `text`, `search`, `help`,
`sidebar`, `interactive`, `services`, `boxoffice`. Names are case-insensitive. Arrows, channel,
fast forward and rewind repeat while held; the others act once.

## Build and test

`make test` (host gcc, Python mock box in `tests/mock_skyq.py`); Hub binaries with
`../build_plugins.sh` (`PLATFORM=v4-time64`, then `v4`).
