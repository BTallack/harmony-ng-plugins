# Samsung Smart TV (Tizen) Plugin

Controls Samsung Smart TVs with Tizen (2016 and later models) over the TV's remote control
WebSocket: every remote key, held keys, apps, text, power state, Wake-on-LAN. It sets the volume over
UPnP. With IP Control, which many of these TVs also have, inputs, picture mode, sound mode and speaker
are selected directly, and the Hub knows the input.

## Setup

1. Device Studio > Add Device > **Samsung Smart TV**. Enter the TV's host name or IP address (give the
   TV a fixed address or a DNS name in your router).
2. Press **Pair with TV**, then choose **Allow** on the TV. The TV gives the Hub a token, kept in
   `/data/harmony/plugin-data/samsung-tv/token-<ip>`. Without pairing the TV asks on the first
   command instead.
3. A TV with **IP Control** asks a second question: see below.
4. Port: `8002` (TLS, 2018 and later models: the default), or `8001` for 2016 and 2017 models.

The TV lists the Hub under the Hub's name (**Hub Name** in the Hub's settings; `Harmony-NG Hub`
on firmware that does not send it). After a rename the TV asks once more to allow it, as a new
device. Keep **Access Notification** at "First Time Only": the TV then asks once per name.

A TV that was allowed once is listed in its **Device Connection Manager** (Settings > General >
External Device Manager); remove the Hub there to pair again.

## IP Control

IP Control is a second connection that many Samsung TVs offer (HTTPS, port 1516, or 1515 up to about
2019). It is optional, and has to be turned on in the TV: **IP Remote** in Settings > Connection >
Network > Expert Settings (up to 2021: Settings > General > Network > Expert Settings).

The TV asks for it separately, so there are two questions, and one press of **Pair with TV** handles
one of them:

1. The first press pairs the remote control and looks for IP Control.
2. If the TV has it, press **Pair with TV** again and choose **Allow** again. A TV that was paired
   by an older version of this plugin asks this at the first press.

Pressing it later checks both and asks only for what is missing. **Choose Allow: if you refuse twice,
the TV may block the Hub.** The plugin never asks on its own, only after you pressed the button. The TV
has to show a normal picture, not Ambient Mode or Art Mode.

After the second question the plugin reads what the TV can do. It decides nothing by model name or
year: each command uses the first way that this TV has, and one that the TV does not have at all is
refused with the reason. Pressing **Pair with TV** reads it again.

- When IP Control does not answer, it rests for 10 s, and commands take the other way at once.
- When the TV rejects the Hub's token, IP Control is not used until you press **Pair with TV**.
- In Ambient Mode and Art Mode a TV refuses many of these commands. They work again after it.

| Setting | Meaning |
|---|---|
| Use IP Control | On by default. Off: the plugin does not look for it |
| IP Control port | Empty: 1516, then 1515 |

## Commands

| Command | Key or action |
|---|---|
| `Up` `Down` `Left` `Right` `Select` `Back` `Exit` `Home` `Menu` `Tools` `Info` `Guide` `Captions` | `KEY_UP` ... `KEY_CAPTION` |
| `VolumeUp` `VolumeDown` `VolumeMute` `ChannelUp` `ChannelDown` `LastChannel` `ChannelList` | volume and channels |
| `Volume` 0-100, `MuteOn` `MuteOff` | set directly, over UPnP, else IP Control |
| `Play` `Pause` `PlayPause` `Stop` `FastForward` `Rewind` `Record` | media keys |
| `0`-`9` `Red` `Green` `Yellow` `Blue` `Input` `HDMI` `HDMI 1`-`HDMI 4` | numbers, colours, sources |
| `KEY_<name>` | any Samsung key, as written (`KEY_AMBIENT`, `KEY_PMODE`, ...) |
| `app:<name or id>` | start an app, see [Apps](#apps) |
| `stop:<name or id>` | close an app |
| `text:<text>` | type into the text field on screen |
| `PowerOn` | on already: nothing. Standby: IP Control, else the power key. Off the network: Wake-on-LAN, again every 5 s for up to 45 s until the TV answers |
| `PowerOff` | IP Control, else the power key while the TV is on (it toggles, so not in standby) |
| `PowerToggle` | power key |
| `Connect` / `Disconnect` | open or close the connection, no key sent |
| `WakeOnLan` | the magic packet only |

### With IP Control

`HDMI 1`-`HDMI 4` and `TV` use IP Control when the TV has it, and the remote key otherwise. The others
need it. Commands marked optional are not on a new device: add the ones you want in Device Studio.

| Command | Action |
|---|---|
| `TV` | input TV |
| `InputAV` `InputComponent` `InputUSB` | other inputs (optional) |
| `PictureStandard` `PictureMovie` `PictureDynamic` `PictureNatural` `PictureFilmmaker` `PictureEco` `PictureCalDay` `PictureCalNight` | picture mode (optional) |
| `SoundStandard` `SoundAmplify` `SoundMovie` `SoundMusic` | sound mode (optional) |
| `SpeakerTV` `SpeakerOptical` `SpeakerExternal` | speaker (optional). `SpeakerExternal`: the device in the TV's list, with several the one used last |
| `Backlight` 0-50, `Contrast` 0-50, `Brightness` -5-5, `Sharpness` 0-20, `Color` 0-50, `Tint` -15-15 | picture settings, with a value (optional) |
| `ArtModeOn` `ArtModeOff` | The Frame only (optional) |
| `Reboot` | restarts the TV (optional) |

Names of modes differ between models. For one that is missing here, add a command of your own:

| Command | Action |
|---|---|
| `input:<value>` `picture:<value>` `sound:<value>` | any value, as the TV writes it: `picture:Entertainment` |
| `speaker:<name>` | an external speaker by the name the TV shows |
| `ip:<method> <name>=<value>` | any other IP Control method: `ip:energySavingSolutionControl energySavingSolution=Off` |

When the remote connection does not work, the keys that IP Control has too go out over it, and volume
and mute over UPnP.

### Answers to the Hub

The plugin answers each command, so a step of an activity can use `"complete": "acked"` and
`"stopOnError"`. For IP Control the answer says that the TV accepted or refused the command, with the
reason. For a remote key it only says that the key was sent, because the TV never confirms one.
`PowerOn` over Wake-on-LAN is answered when the first packet is out.

### Held buttons

A held remote button holds the key on the TV (`Press`, then `Release`): the TV repeats it
itself, and the plugin releases it when no repeat or release came for 600 ms.

## Apps

`app:youtube` starts an app by its name, `stop:youtube` closes it. Any app that is installed on the TV works
under the name the TV shows, without regard to capitals and spaces: `app:Prime Video`, `app:primevideo`.
Short names that always work: `youtube`, `netflix`, `prime`, `disney`, `spotify`, `plex`, `appletv`,
`max`, `twitch`, `browser`. A Samsung app ID works too: `app:111299001912`.

- The ID of an app differs by model and region, so the plugin asks the TV for its list of apps. That needs
  **Pair with TV**; the short names and IDs also work without it.
- The plugin asks for the app on port 8001 of the TV, and learns there when it is not installed. A TV that
  does not start it there gets the command over the remote connection, which gives no answer.
- An app that was installed a moment ago is found after about 30 s.

## The Frame

A Frame in Art Mode is on, but nobody watches it. With IP Control the plugin reads Art Mode, and with
**The Frame: report Art Mode as off, and PowerOn ends it** (on by default):

- Art Mode is reported as `off`, so an activity that needs the TV switches it on.
- `PowerOn` ends Art Mode and shows a normal picture.
- `PowerOff` switches the TV off completely, also from Art Mode.

With the setting off, Art Mode counts as `on` and `PowerOn` leaves it alone. `ArtModeOn` and `ArtModeOff`
set it directly. Without IP Control the plugin cannot see or change Art Mode.

## HDMI inputs

With IP Control `HDMI 1`-`HDMI 4` select the input directly. Without it they are remote keys, and some
models ignore those (seen on a 2019 QE65Q90R, where `HDMI` still steps to the next input). For a TV that
ignores them and has no IP Control, use the
**Samsung Smart TV (Tizen)** device template (Harmony-NG 3.1.1 and later): it makes a combined
device that sends the HDMI inputs as infrared from the Hub and everything else through this
plugin. Up to 1.1.0 this plugin sent them as infrared itself (the HDMI via IR setting); a device
that relied on it should be created again from the template.

A device made from that template keeps its infrared commands. To send the inputs over the network once
IP Control is paired, open the device's **Commands**, choose **Add command** and **Plugin**, and add `HDMI 1` to
`HDMI 4` from the plugin's catalogue. Then delete the four infrared commands of the same name: as long as they
are there, they are the ones that are sent. Check the keys and activity steps that use them afterwards. The key
code of an infrared command cannot be changed to one of the plugin, the app refuses it.

## Wake-on-LAN

Turn on **Settings > General > Network > Expert Settings > Power On with Mobile** (name varies
by year). The plugin learns the TV's MAC while it is on; or set **MAC Address** on the device.

## Volume

`Volume`, `MuteOn` and `MuteOff` need no pairing: they use UPnP, which the plugin finds by itself.
`VolumeUp` and `VolumeDown` stay remote keys, because the TV repeats a held key itself.

### With a soundbar or receiver

With a soundbar as the TV's speaker the TV changes the soundbar, but it does not notice a change made on the
soundbar: with its remote or buttons, by infrared or over the network. Its number then stays old until its next own
volume key (`VolumeUp`, `VolumeDown`), and is right from then on (measured on a QE65Q90R with an HW-Q90R on eARC).
While it is old, setting that same value with `Volume` may do nothing.

So link the TV and the soundbar in the Hub (**Linked devices**) when the soundbar has a plugin that reports its
volume, such as `samsung-soundbar`. The plugin then reports as the volume of the TV:

| The TV plays through | Reported volume and mute |
|---|---|
| its own speakers, or it is not known (that needs IP Control) | the TV's own |
| an external speaker, and exactly one linked device that is not off reports a volume | those of the linked device |
| an external speaker, and no such device reports a volume, or several do | the TV's own, which can be old. The mute only over UPnP: IP Control says "not muted" then, even when it is |

The Hub does not say what kind of device a linked one is, so its volume counts whatever it is, also that of a media
player. When more devices report a volume, link only the soundbar or receiver to the TV. The same goes for a
soundbar that is on the Hub twice, for example also through Home Assistant: link one of the two. With several the
log says so once.

The plugin only reads what the linked device reports to the Hub. It never sends it a command: `Volume`, `MuteOn`,
`MuteOff` and the volume keys of this device go to the TV. This needs a Hub with the capability `plugin_events`.

## State

With firmware that has the `plugin_state` capability the plugin tells the Hub whether the TV is on,
also when it was switched with its own remote. Set the device's **State source** to the plugin
(`"stateSource": "plugin"`; on a combined device `samsung-tv` has to be its primary plugin). Without
it the TV is not asked. The plugin reads the Hub's device list once a minute, so a change takes up to
a minute to count. Up to 8 devices.

The state comes from `PowerState` in `http://<tv>:8001/api/v2/`, a plain request that does not need
the pairing, does not open the remote control connection and does not wake the TV:

| The TV | Reported |
|---|---|
| answers `on` | `on` |
| answers `standby` | `off` |
| no answer to 3 requests in a row, and it was seen before (since the plugin started, or it took a connection from the Hub once) | `off` |
| the same, but no TV was ever seen at that address | not available, `unknown` |
| answers without a `PowerState` (models before 2018), or with an error, or takes the connection and says nothing, 3 times in a row | available, `unknown`; never `off` |
| cannot be asked: the Hub has no network, or finds no address for the host name | not available, `unknown` |

- The TV is asked every 2 s, every 5 s once it is silent or gives no `PowerState`, and every 0.5 s
  for up to 15 s after a power command. So `on` and `standby` reach the Hub within 2 to 3 s. A TV
  that goes silent without a `standby` first is `off` after 5 to 8 s.
- A QE65Q90R (2019) says `standby` 1.5 s after `PowerOff`, goes silent 33 s later, and says `on`
  2 to 8 s after it was woken.
- A TV before 2018 is known to be off (it is silent), but not to be on.
- A TV that lost its network looks like one that is off.
- Remote keys never wait for these requests. A command over IP Control waits for the one that runs, usually 50 ms.

While the TV is on, these are read every 10 s, and 1, 2 and 4 s after a command that may change them:

| | From | Unknown when |
|---|---|---|
| input | IP Control | no IP Control, an app is on the screen, the TV does not say whether one is, or right after an input command |
| app | IP Control | no app, or one that the TV's own short list does not have |
| volume, muted | UPnP, else IP Control. With an external speaker the linked device, see [Volume](#with-a-soundbar-or-receiver) | the TV does not say it |

- The input is reported under the name it has in the device's list of inputs on the Hub. The plugin finds
  it by the command of that input: a `samsung-tv` command, or an infrared one whose name says it
  (`HDMI 1`, `InputHdmi1`). Without a list it is the plugin's own name, such as `HDMI 2`.
- In standby nothing but the power is asked, so the plugin does not keep the TV awake.
- TVs before 2018 do not say over port 8001 whether they are on. With IP Control the plugin asks there.

### Commands that go another way

On a Hub with the `plugin_events` capability the plugin hears of commands that did not go through it, such as
an infrared one of a combined device. It then only reads the TV, and sends nothing:

- After a power command, also one for a device that is linked to the TV, the TV is asked every 0.5 s for up to 15 s.
  A change is reported at once, and so is a TV that was already on or off as the command wants it.
- After an input or volume command these are read 1, 2 and 4 s later. So they are when a linked device goes on or
  off, because the TV may change its speaker then.
- When a power or input command changed nothing, the state is reported once more after 2.5 s. So a step with
  `"complete": "verified"` and `"on_fail": "retry"` sends the command again when the TV did not take it. Its
  `timeout_ms` has to be longer than the TV needs to say `on`: a slower TV gets the command twice, which does no
  harm with separate codes for on and off.
- A change in the Hub's device list counts at once.
- A new volume of a linked device is reported within about a second.

Older firmware sends no events. The plugin then sees such a change with its usual reads: `on` can come 2 s late,
or 5 s after a long standby.

## A report about your TV

The plugin's program can print what a TV has. It only reads: it sets nothing, shows no question on the TV,
and prints no address, token or ID. On the Hub:

```
LD_LIBRARY_PATH=/data/harmony/lib HARMONY_PLUGIN_DATA=/data/harmony/plugin-data/samsung-tv \
  /data/harmony/plugins/samsung-tv/bin/samsung_tv --probe <host name or IP address>
```

Please add its output to an issue about a model that is not listed below.

## What is tested

| | |
|---|---|
| On a real TV (QE65Q90R, 2019) | remote keys, power on and off, power state, Wake-on-LAN; pairing IP Control from a Hub (port 1515, about 50 ms for each request), also on a TV that was paired before; with it `HDMI 1`-`HDMI 4` and `TV`, the picture modes standard and movie, the sound modes standard and amplify; input, app and power in the state, also after its own remote and after its network was gone; the volume and mute keys with a soundbar as its speaker; the volume in the state with that soundbar, not linked, and volume and mute with it linked (HW-Q90R with the `samsung-soundbar` plugin), also after a change on the soundbar over the network and by infrared; reading and setting the volume over UPnP, from a computer; `app:youtube` and `stop:youtube`; an input command by infrared, seen through the events of the Hub |
| Against a simulated TV only | the other commands over IP Control, `Volume`, `MuteOn` and `MuteOff`, the volume in the state with the TV's own speakers, or with several linked devices, other apps by name, Art Mode |
| Needs a tester | IP Control on 2020 and later models (port 1516), 2016 to 2018 models, The Frame and its Art Mode. The names of `PictureFilmmaker`, `PictureEco`, `SoundMovie`, `SoundMusic` and `SpeakerOptical` and the ranges of the picture settings are reported by others |

## Notes

- TLS: the TV's self-signed certificate is accepted on the first connection and its key is
  pinned (`tv-<ip>.pin`, and `ipc-<ip>-<port>.pin` for IP Control); a different key later is refused.
  **Pair with TV** trusts a new one. The TV then asks again, because a new key does not get the old tokens.
- The tokens are in `token-<ip>` and `ipc-token-<ip>`, readable by the plugins only. What the TV can do
  is in `caps-<ip>`.
- UPnP is plain HTTP on the local network. Its address is in `caps-<ip>` too.
- Needs Hub firmware with the shared BearSSL (`libbearssl.so.0`): the Hub refuses the install
  on older firmware.
- Protocol as implemented by [samsungtvws](https://github.com/xchwarze/samsung-tv-ws-api) (MIT).
  Pre-2016 models (Orsay, port 55000) are not supported.
