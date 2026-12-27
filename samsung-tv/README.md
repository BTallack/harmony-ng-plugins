# Samsung Smart TV (Tizen) Plugin

Controls Samsung Smart TVs with Tizen (2016 and later models) over the TV's remote control
WebSocket. Every remote key, held keys, apps, text, power state, Wake-on-LAN.

## Setup

1. Device Studio > Add Device > **Samsung Smart TV**. Enter the TV's host name or IP address (give the
   TV a fixed address or a DNS name in your router).
2. Press **Pair with TV**, then choose **Allow** on the TV. The TV gives the Hub a token, kept in
   `/data/harmony/plugin-data/samsung-tv/token-<ip>`. Without pairing the TV asks on the first
   command instead.
3. Port: `8002` (TLS, 2018 and later models: the default), or `8001` for 2016 and 2017 models.

The TV lists the Hub under the Hub's name (**Hub Name** in the Hub's settings; `Harmony-NG Hub`
on firmware that does not send it). After a rename the TV asks once more to allow it, as a new
device. Keep **Access Notification** at "First Time Only": the TV then asks once per name.

A TV that was allowed once is listed in its **Device Connection Manager** (Settings > General >
External Device Manager); remove the Hub there to pair again.

## Commands

| Command | Key or action |
|---|---|
| `Up` `Down` `Left` `Right` `Select` `Back` `Exit` `Home` `Menu` `Tools` `Info` `Guide` `Captions` | `KEY_UP` ... `KEY_CAPTION` |
| `VolumeUp` `VolumeDown` `VolumeMute` `ChannelUp` `ChannelDown` `LastChannel` `ChannelList` | volume and channels |
| `Play` `Pause` `PlayPause` `Stop` `FastForward` `Rewind` `Record` | media keys |
| `0`-`9` `Red` `Green` `Yellow` `Blue` `Input` `HDMI` `HDMI 1`-`HDMI 4` | numbers, colours, sources |
| `KEY_<name>` | any Samsung key, as written (`KEY_AMBIENT`, `KEY_PMODE`, ...) |
| `app:<name or id>` | launch an app: `youtube`, `netflix`, `prime`, `disney`, `spotify`, `plex`, `appletv`, `max`, `twitch`, `browser`, or a Samsung app id (`app:3201907018807`) |
| `text:<text>` | type into the text field on screen |
| `PowerOn` | `PowerState` from `http://<tv>:8001/api/v2/`: standby: power key; off the network: Wake-on-LAN |
| `PowerOff` | power key while the TV is on (it toggles, so not in standby) |
| `PowerToggle` | power key |
| `Connect` / `Disconnect` | open or close the connection, no key sent |
| `WakeOnLan` | the magic packet only |

A held remote button holds the key on the TV (`Press`, then `Release`): the TV repeats it
itself, and the plugin releases it when no repeat or release came for 600 ms.

## HDMI inputs

`HDMI 1`-`HDMI 4` go to the TV over the network, and some models take them. Others ignore them
(seen on a 2019 QE65Q90R, where `HDMI` still steps to the next input). For such a TV, use the
**Samsung Smart TV (Tizen)** device template (Harmony-NG 3.1.1 and later): it makes a combined
device that sends the HDMI inputs as infrared from the Hub and everything else through this
plugin. Up to 1.1.0 this plugin sent them as infrared itself (the HDMI via IR setting); a device
that relied on it should be created again from the template.

## Wake-on-LAN

Turn on **Settings > General > Network > Expert Settings > Power On with Mobile** (name varies
by year). The plugin learns the TV's MAC while it is on; or set **MAC Address** on the device.

## Power state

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
- A TV that is switched by infrared: the Hub tells the plugin when it sent the command (from the firmware
  with the capability `plugin_events` on). The TV is then asked as after a power command of the plugin: a
  change is reported at once, and a TV that did not react is reported once more after 2 to 3 s. So a step with
  `"complete": "verified"` and `"on_fail": "retry"` sends the infrared command again when the TV did not take
  it. Its `timeout_ms` has to be longer than the TV needs to say `on`: a slower TV gets the command twice, which
  does no harm with separate codes for on and off. On older firmware `on` can come 2 s late, or 5 s after a
  long standby.
- The same happens after a power command of a device you linked to the TV.
- A TV before 2018 is known to be off (it is silent), but not to be on.
- A TV that lost its network looks like one that is off.
- Input, volume and app are not reported: the TV does not give them reliably here.
- Keys never wait for these requests.

## Notes

- TLS: the TV's self-signed certificate is accepted on the first connection and its key is
  pinned (`tv-<ip>.pin`); a different key later is refused (delete the file to trust a new one).
- Needs Hub firmware with the shared BearSSL (`libbearssl.so.0`): the Hub refuses the install
  on older firmware.
- Protocol as implemented by [samsungtvws](https://github.com/xchwarze/samsung-tv-ws-api) (MIT).
  Pre-2016 models (Orsay, port 55000) are not supported.
