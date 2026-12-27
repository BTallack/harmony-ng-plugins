# Xbox Plugin

Tells the Hub whether an Xbox is on and which app runs, and sends media keys, all over the local
network (SmartGlass, UDP port 5050). No Microsoft account, no pairing, no cloud.

**Power stays on infrared.** A sleeping console takes no command over the network, power on
included, and one that is on ignores the network's power off. Use the plugin in a Combined device:
infrared switches the console and sends the controller buttons, the plugin reports what the console did.

## What was tried on a real console

On a Series X in Sleep mode, with the plugin on a Hub:

| What | Real console |
| :--- | :--- |
| On and off | works: reported about 2 s after the infrared power on, 1.5 to 4.5 s after the power off |
| Session without an account, running app | works, also after a restart of the plugin and with a second client connected |
| Media keys in YouTube | all work: `Pause`, `Play`, `PlayPause`, `Stop`, `Next`, `Previous` (start of the video), `Rewind`, `FastForward` (jumps ahead and pauses) |
| Media keys in Spotify | the same, but `Rewind` does nothing. `Previous` is the start of the song, twice the song before |
| Find my Xbox | works |
| Power on and off over the network | ignored by the console, so not in the plugin |
| Controller buttons over the network | the console acknowledges them and does nothing on most tries, so not in the plugin: use infrared |
| What plays (title, artist, playing or paused) | the console never sent it, so not in the plugin |
| **Whether an open session keeps the console awake** | **not tried yet** |

The plugin is based on the
[protocol documentation of OpenXbox](https://openxbox.org/smartglass-documentation/).

## Setup

1. Device Studio > Add Device > **Xbox**. Turn the console on and press **Find my Xbox**, or enter
   its IP address (Settings > General > Network settings > Advanced settings). A console on another
   network or VLAN is not found, but works by address. Give it a fixed address in the router.
2. For the app and the media keys, the console must allow connections without an account: "Allow
   connections from any device" in its Xbox app preferences (Settings > Devices & connections >
   Remote features). On and off work without it.
3. For power, make it a Combined device with infrared and set its **State source** to the plugin:

```json
{ "name": "Xbox", "type": "Combined", "transports": ["ir", "plugin"], "plugin": "xbox",
  "stateSource": "plugin", "config": { "host": "192.168.1.50" } }
```

| Field | What |
| :--- | :--- |
| `host` | IP address or host name of the console |

## Device state

Only a device whose State source is the plugin is watched. The plugin reads the Hub's devices once a
minute, so one that was just saved can stay `unknown` that long. Needs firmware with the
`plugin_state` capability.

| Field | From |
| :--- | :--- |
| `power` | `on` when the console answers a request, sent every second. `off` when 4 requests in a row have no answer: after the first one the next follow 0.2 s apart, so 1 to 2 s after the console goes silent. One to three lost packets change nothing |
| `available` | False (and `power` `unknown`) when the Hub loses its network while the console is on, and until a console has answered once from this address: a wrong address must not look like an Xbox that is off. The address is kept, so after a restart of the plugin a silent one is `off` |
| `app` | The app or game in focus: `Home` for the dashboard, `Xbox.Guide` while the Guide is open, else the name in its package, such as `Netflix`. Some games have only a number there; their real name is known to Microsoft's servers alone |
| `volume`, `muted`, `input`, `playing` | Always null |

**Is it the console or the network?** When the console is silent, the plugin also asks the default
gateway (a ping). The gateway answers: the console is off. It does not: the state stays as it is for
up to 1.6 s (a short gap in the Wi-Fi), then it is `unknown` until one of them answers. A gateway that
never answered a ping is not counted, and a silent console is then off; after a restart of the plugin
its state stays `unknown` in that case. An Xbox that is already off stays `off` when the network goes,
unless the Hub's own link is down.

A change is reported at once, but at most one report goes out per second (the Hub refuses more), so
an off right after another change can come up to a second later. Without a change there is one every
5 s, and one the Hub did not take is sent again after a second.

**A console that is unplugged or off the network looks like one that is off.** The network cannot
tell them apart. So does one that got another address from the router: give it a fixed one. When
another Xbox answers at the address, the log says so.

## Commands

| Command | Action |
| :--- | :--- |
| `PlayPause` `Play` `Pause` `Stop` `Next` `Previous` `FastForward` `Rewind` | Media keys for the app in focus, once per press. What a key does is up to the app |

- A key waits up to 1.8 s for the session. Then, or at once when the Xbox is off or refuses the
  session, it is dropped and the answer to the Hub says why. It counts as done when the console
  acknowledges it: whether the app did something is not known. One whose session ends before that
  is not sent again.
- `Power...` commands are refused: they belong on infrared.

## The session

It opens when the console is on, stays open while it is, and is closed when the plugin stops, the
device goes, or its address changes. A device that is not watched gets one at its first key, for 60 s
after the last. The plugin sends a sign of life every 3 s; nothing heard for 10 s, and a new session
is opened. When the console refuses one, or ends it within a minute, the log says why, on and off go
on working, and the plugin tries again after 5 s, 10 s and so on up to 5 minutes, and at each power on.

Each session has new keys (P-256, AES-128-CBC, HMAC-SHA-256, from the Hub's BearSSL). The console's
own key is taken as it comes on the local network, as every SmartGlass client does without an
account.

Up to 4 consoles and 8 devices. Stored on the Hub: the last 8 addresses an Xbox answered from
(`consoles` in the plugin's data folder), nothing else. Log: `/tmp/plugins/xbox.log`.

## Test

`scripts/run_host_tests.sh` runs `test_xbox.c` (packets and keys against fixed vectors, cut, changed
and random packets, the network check), with and without `-fsanitize=address,undefined`, and
`test_fake_xbox.py`, with it only: two fake consoles, a fake gateway and a fake Hub (state and its
timing, lost packets, the handshake and the encrypted session, media keys, malformed, old and
repeated packets, a session lost, closed or refused, a Hub without a network, the search, a clean
end). Its groups run at the same time, about half a minute in all; `test_fake_xbox.py <bin> <work>
network` runs one of them.
