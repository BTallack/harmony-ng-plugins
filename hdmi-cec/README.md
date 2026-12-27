# HDMI-CEC Plugin

Controls TVs, AV receivers and players over HDMI-CEC, through the HDMI port of the Linux system
harmony-ng runs on (harmony-ng-linux on a Raspberry Pi). The Pi's HDMI cable becomes a control
link to every CEC device on the HDMI chain: power with each device's real power state, inputs,
volume and mute with the receiver's real volume, and navigation and transport keys.

**Linux only.** A Harmony Hub has no HDMI port, so this plugin is built for `linux-arm64`,
`linux-armhf` and `linux-x86_64` only (its manifest's `platforms`). It needs a kernel HDMI-CEC
adapter at `/dev/cec0`. Raspberry Pi OS has one on every Pi with HDMI. Set `HNG_CEC_DEVICE` to use
another adapter.

Tested on a Raspberry Pi 3A+ (Raspberry Pi OS trixie) with an LG OLED TV, a Denon AVR-S750H and
an Apple TV 4K.

## Setup

1. Plug the Pi into a free HDMI input of the TV or receiver. It needs no picture.
2. Turn on HDMI control on each device: LG SIMPLINK, Samsung Anynet+, Sony Bravia Sync, Denon/Marantz
   "HDMI Control", Apple TV "Control TVs and Receivers", and so on.
3. Device Studio > Add Device > **HDMI-CEC Device**, then press **Find devices**. It lists every
   device that answers, with its HDMI address, its role and the name it gives, for example
   `0.0.0.0 TV (TV); 2.0.0.0 Audio system (AVR-S750H); 2.5.0.0 Playback 1 (Apple TV)`.
4. Put the device's **Target**: `tv`, `audio` (the receiver or soundbar), or an HDMI address such
   as `2.5.0.0`. An address also works for a device that does not take part in CEC itself (an Xbox
   with CEC off): `InputSelect` still switches to it.

The plugin joins the bus as a Playback device named "Harmony", or uses the logical address the
adapter already has.

| Field | Default | What |
|---|---|---|
| `target` | `tv` | `tv`, `audio` (also `receiver`, `avr`, `soundbar`), an HDMI address (`2.5.0.0`), or a logical address (0-14) |

## Commands

| Command | Action |
|---|---|
| `PowerOn` | TV: Image View On. When the TV is in deep standby and does not answer, the plugin wakes the receiver instead, and the receiver wakes the TV. Other devices: the Power On key |
| `PowerOff` | Standby to the target. Many TVs put the whole chain in standby when they go off |
| `PowerToggle` | The Power key |
| `PowerOffAll` | Standby to every device (broadcast). Devices with CEC off stay on |
| `InputSelect` | Switches the TV and receiver to the target's HDMI address (Set Stream Path) |
| `InputHdmi1` ... `InputHdmi5` | HDMI input N of the target (`tv`: 1.0.0.0, ...; a receiver at 2.0.0.0: 2.1.0.0, ...) |
| `VolumeUp` `VolumeDown` | One step per tap. Held: steps until the release |
| `MuteToggle` `MuteOn` `MuteOff` | Mute. `MuteOn` and `MuteOff` read the receiver's mute first and send nothing when it is already right |
| `DirectionUp/Down/Left/Right` `Select` `Back` `Home` | Navigation keys, also held |
| `Play` `Pause` `PlayPause` `Stop` `Rewind` `FastForward` `SkipForward` `SkipBack` | Transport keys |
| `ChannelUp` `ChannelDown` `Info` `Number0` ... `Number9` | More keys |

Also accepted: `OK`, `Menu`, `Setup`, `Exit`, `PrevChannel`, `InputNext`, `Guide`, `PageUp`, `PageDown`,
`Record`, `Eject`, `Next`, `Previous`, `Red`, `Green`, `Yellow`, `Blue`, `Mute`, and the digits
`0`-`9`.

## How it behaves

- **State:** every device with state reporting on is asked for its power status every 15 seconds
  and 1.5 seconds after a command. The receiver also reports its volume and mute. A TV in deep
  standby stops answering on CEC: it is reported off, not unavailable.
- **Volume:** receivers often ignore a quick key tap and report a change late, and every further
  key press is another step. So a tap holds the key down once, polls the receiver's volume until
  it changes (8 polls at most), then lets go. That gives exactly one step, in 0.6 to 1.4 s on a
  Denon AVR-S750H. Many receivers ignore the CEC command for an absolute volume, so `SetVolume` is
  not offered.
- **Held keys:** press and repeat keep the key down. The release lets it go, or the plugin does
  after 600 ms with no repeat.
- **Finding devices:** the bus is scanned (each of the 15 logical addresses asked for its HDMI
  address and name) only when a command needs an HDMI address, at most every 5 minutes, and again
  when a device is not found (at most every 30 seconds). `tv` and `audio` need no scan.
- **Waking up:** a receiver may not answer on CEC for 20 to 30 seconds after it powers on.

Set `HNG_CEC_DEBUG=1` in the plugin's environment to log every CEC message with its result and
time.

## Tests

`test_fake_cec.py` runs the plugin against a fake HDMI-CEC bus (`HNG_CEC_DEVICE=unix:<path>`)
that behaves like the one it was written on: an LG TV that stops answering in deep standby, a
Denon receiver that ignores a quick volume tap, reports a step late and wakes the TV, an Apple TV,
and an Xbox with CEC off. `scripts/run_host_tests.sh` runs it.
