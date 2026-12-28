# Samsung Soundbar Plugin

Controls Samsung soundbars over the local network, without a cloud. The plugin asks each soundbar what it
has and uses that: it does not decide by model name or year. What a soundbar does not offer is refused with
the reason.

## Will it work with my soundbar?

Press **Find and check**: the plugin then says what works. Nothing changes on the soundbar.

| Soundbars | What works | How |
|---|---|---|
| Wi-Fi models with Samsung's older network API, such as the HW-Q90R (2019), HW-Q900T (2020) and HW-Q950A (2021) | nearly everything, with changes as they happen | that API ("WAM") |
| 2024 and later, such as HW-Q990D, Q930D, Q800D, QS730D, S800D, S801D, S700D, S60D, S61D, LS60D, Q990F, Q990H | power, volume, mute, inputs, sound modes, woofer up and down | IP control, which has to be turned on (below). **Untested, it needs a tester** |
| Models with neither of the two, reported for the HW-Q990B and HW-Q990C (2022, 2023) | volume and mute at most | UPnP, if the soundbar answers there |
| Without a network connection | nothing | use infrared |

The years are approximate. Samsung's Wi-Fi speakers with the older API may work too, with the functions
they have.

### Soundbars with neither API

Some models from about 2020 to 2023. **Find and check** tells you. Two ways to control them (both reported by
others, not tested by us):

1. **Home Assistant with [LocalThings](https://github.com/mbillow/localthings)**, which controls many of
   them on the local network. The Harmony-NG integration for Home Assistant exports its media player to the
   Hub, where it is a device like any other. It needs the soundbar's key, a Home Assistant that runs all the
   time, and Harmony-NG 4.0.1 or later. This plugin is not needed for it.
2. **Infrared** for power, inputs and sound modes, and this plugin for volume and mute if the soundbar
   answers over UPnP. The **Samsung Soundbar** device template makes such a device.

## Setup

1. 2024 and later models: turn on **IP control** in the SmartThings app: soundbar, Settings, IP control.
   Some models or firmware versions do not show it.
2. Turn the soundbar on. Device Studio > Add Device > **Samsung Soundbar**.
3. Press **Find and check**. Without an address the plugin searches the network and fills in the soundbar
   it finds. With several it lists them: enter the address of one.
4. Give the soundbar a fixed address or a host name in your router.

| Setting | Meaning |
|---|---|
| MAC address | for `PowerOn` over Wake-on-LAN. Learned while the soundbar is on |
| Highest volume | volume commands stop here |
| Volume change for each press, for each repeat while held | 1 and 2 |
| Infrared code of the SOUND MODE key | see [Sound mode](#sound-mode) |

Press **Find and check** again after the soundbar got a function it did not have before, for example after
turning on IP control. After a firmware update the plugin checks by itself, when the soundbar tells its version.

## With a TV

- **Power:** with a TV on HDMI eARC or ARC the soundbar usually follows the TV over HDMI-CEC. If yours
  does, leave `PowerOn` and `PowerOff` out of the activity.
- **Volume:** use one plugin for the volume in an activity, this one. A volume set on the soundbar does not
  reach the TV, so the TV would show and set old values.

## Commands

| Command | Action |
|---|---|
| `PowerOn` `PowerOff` `PowerToggle` | on already, or off already: nothing. `PowerOn` with a soundbar that does not answer: Wake-on-LAN, again every 5 s for up to 45 s |
| `VolumeUp` `VolumeDown` `Volume` 0-100 | held buttons repeat, and the steps add up when the soundbar is slower |
| `MuteOn` `MuteOff` `MuteToggle` | |
| `InputTV` | the sound of the TV over eARC or ARC plays through the soundbar. The older API calls that input "optical" |
| `InputHDMI1` `InputHDMI2` `InputBluetooth` | |
| `SoundStandard` `SoundSurround` `SoundGame` `SoundAdaptive` | sound mode, see below |
| `WooferUp` `WooferDown` | |

Optional ones, which you add in Device Studio:

| Command | Action | Needs |
|---|---|---|
| `InputOptical` `InputWiFi` | | |
| `InputAux` `InputCoaxial` `InputUSB` | | older API |
| `InputTVSpeakers` | the other way round: the TV's own speakers play, not the soundbar. Takes about 7 s | older API |
| `SoundMovie` `SoundMusic` `SoundClearVoice` `SoundDTSVirtualX` | not on every model | |
| `EQNone` `EQPop` `EQJazz` `EQClassic` `EQCustom` | equalizer preset. It also changes the sound mode to standard, and `EQNone` does not bring it back | older API |
| `BassUp` `BassDown` `TrebleUp` `TrebleDown` | | older API |
| `RearUp` `RearDown` | with rear speakers | older API |
| `SleepTimer` 0-480 | minutes, 0: off | older API |
| `VoiceFeedbackOn` `VoiceFeedbackOff` | | older API |
| `Play` `Pause` `Stop` | music over Wi-Fi | older API |
| `WakeOnLan` | only the packet | |

Commands of your own, for a value that is missing here:

| Command | Action |
|---|---|
| `input:<value>` `sound:<value>` | any value, as the soundbar writes it: `sound:MOVIE` |
| `eq:<name>` | a preset from the soundbar's own list |
| `uic:<Method> <type>:<name>=<value>` | any method of the older API: `uic:SetAutoUpdate str:autoupdate=off`. `cpm:` for the music services |
| `ip:<method> <name>=<value>` | any method of IP control |

The plugin never sends the methods for a reset, the network, the region, the update server or the service
mode, whatever the command says.

### Sound mode

Some soundbars of the older kind have no command for the sound mode: it can only be read. The HW-Q90R, the
HW-Q900T and the HW-Q950A are three of them.
The plugin tries the network first. When that does nothing, the Hub sends the SOUND MODE key of the soundbar's
remote by infrared, and the plugin reads the mode over the network after each press until it is the right one.
This takes about 4 to 9 s on a HW-Q90R and 2 to 5 s on a HW-Q950A, and the soundbar passes through the modes between. Other commands do not wait for it. It
needs an infrared blaster of the Hub that reaches the soundbar.

The code of that key is in the device's settings. The one there works with the HW-Q90R and the HW-Q950A. If yours needs another
one, learn the key on an infrared device and copy its code. Enter `none` to turn the infrared off: an empty field
gets the default again.

**While an app plays on the TV, the TV can hold the sound mode** (seen with a 2019 TV: the entry in the TV's
menu is grey). Then nothing changes it, the soundbar's own remote neither, and the command says so. Pause and
try again.

**A game console can do the same.** With an Xbox on the same TV, the TV chose Game for picture and sound by
itself, and no sound mode command works then: the soundbar shows "Not Available". It also shows that once when
the TV changes to the console, without any command of the Hub.
Over the network the soundbar still told the mode from before, so what the plugin reads can be wrong while the
TV holds the mode: a command for that old mode is answered as done and changes nothing.

After the console the soundbar can stay on Game. To get your mode back, end the start steps of your other
activities with **Switched**, a delay of 5 s and, for example, `SoundAdaptive`. These steps run in the
background, and nothing is sent when the soundbar is on that mode already. Tested with an Xbox, a 2019 TV and a
HW-Q90R, also with everything switched off in between.

### Answers to the Hub

The plugin answers each command when the soundbar confirmed it, or when the value read back is the new one. For
a `uic:`, `cpm:` or `ip:` command, an answer of the soundbar that is no refusal is enough.
So a step of an activity can use `"complete": "acked"` and `"stopOnError"`. `PowerOn` over Wake-on-LAN and
`InputTVSpeakers` are answered when they went out, an input command during Wake-on-LAN at once (the last one is
sent when the soundbar answers), and a sound mode by infrared that takes longer than 3.5 s as
soon as the mode moves.

## State

The plugin tells the Hub whether the soundbar is on, its input, volume and mute, and on Wi-Fi whether
something plays.

| | Older API | IP control | UPnP only |
|---|---|---|---|
| How | the soundbar tells of each change, also of those made with its own remote. All of it is read every 60 s | read every 5 s, every 30 s while it is off | read every 10 s |
| Power, input | yes | yes | unknown |

- The input is reported under the name it has in the device's list of inputs on the Hub, by the command of
  that input. Without a list it is the plugin's own name, such as `InputHDMI1`.
- A HW-Q900T goes to the TV speakers by itself, about 10 s after a change to HDMI (seen with the TV off). When
  TV speakers are not in the device's list of inputs, the plugin reports the input the soundbar is on.
- A soundbar that was seen before and does not answer 3 times in a row, or closes its port, is `off`. One
  that lost its Wi-Fi looks the same.
- Only a device whose state comes from the plugin is followed.

### With a linked TV

A TV often switches its soundbar on and off over HDMI. Link the two devices in the Hub (**Linked devices**),
and the plugin reads the soundbar every second, for up to 15 s, when the TV goes on or off or gets a power
command. It only reads, and never switches the soundbar because of the TV. After an infrared power or input
command for the soundbar itself it does the same, and reports the state once more after 2.5 s when nothing
changed.

This needs a Hub with the `plugin_events` capability. On older firmware the plugin works too, and sees such a
change with its usual reads.

## What is tested

| | |
|---|---|
| On a real HW-Q90R (2019, firmware 1012.6), with the plugin on a Hub | finding it, power, volume with held buttons, mute, the inputs TV, HDMI 1, HDMI 2, Bluetooth and Wi-Fi, the four sound modes by infrared, equalizer presets, bass, treble, woofer, live state, also after its own remote and with the TV switching it on and off |
| On a HW-Q900T (2020, firmware 1022.0), by its owner, with a test build | finding it, power, volume, mute, the inputs TV, HDMI 1, HDMI 2 and Bluetooth, equalizer presets, bass, treble, woofer. The network did not change the sound mode; by infrared it is not tested yet. Wi-Fi did not switch, also not by hand |
| On a HW-Q950A (2021, firmware 1011.1), by its owner, with version 1.0.1 | power, volume, mute, the inputs HDMI 1, HDMI 2 and Bluetooth, the four sound modes by infrared, woofer, rear level |
| Its API, by hand on the HW-Q90R | rear level, sleep timer, voice feedback, TV speakers |
| The same API, by hand, by its owner | HW-Q950A: bass, treble, an equalizer preset. The network did not change the sound mode. Wi-Fi did not switch; when something else had selected it, the soundbar did not tell its input |
| Against a simulated soundbar only | everything else, and all of IP control |
| Needs a tester | IP control on a 2024 or later model; the older API on port 55001; the plugin itself on other models than these three; the sound mode by infrared on a HW-Q900T; which models without the two APIs answer over UPnP |

### Confirmed models

| Model | Connections | By |
|---|---|---|
| HW-Q90R | older API on port 56001, UPnP | us |
| HW-Q900T | older API on port 56001 | BTallack |
| HW-Q950A | older API on port 56001 | aurelmarius |

To add yours, run this on the Hub over SSH and post what it prints in an issue. It only reads, and it prints no
address, name or number of your device:

```sh
LD_LIBRARY_PATH=/data/harmony/lib \
  /data/harmony/plugins/samsung-soundbar/bin/samsung_soundbar --probe <address of the soundbar>
```

## Notes

- IP control: the soundbar gives the Hub a token without a question. Another app can make it invalid. The
  plugin then takes a new one, but not more than three in 10 minutes, because too many requests can lock out
  the other apps, SmartThings included. **Find and check** starts again at once.
- The certificate of IP control is accepted on the first connection and its key is pinned. **Find and check**
  trusts a new one.
- A soundbar with the older API has a list of its inputs, and **Find and check** shows it. An input of that
  list never counts as missing. One that the list says no to does after one try without a reaction, any other
  one when the soundbar refuses it or does nothing twice. The first 5 s after power on do not count, and an
  input command is repeated during them. **Find and
  check** asks again.
- What a soundbar has is kept in `caps-<address>` in `/data/harmony/plugin-data/samsung-soundbar`, the token in
  `ipc-token-<address>`, readable only by the plugins.
- The older API and UPnP are plain HTTP on the local network.
- Up to 8 soundbars.
- Written from our own tests and from public documentation of these APIs.
