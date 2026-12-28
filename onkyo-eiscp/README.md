# Onkyo / Pioneer / Integra AV receiver (eISCP)

Controls Onkyo, Pioneer (2016 and later) and Integra network AV receivers over **eISCP** (TCP port
60128), the local network control protocol of these receivers. One persistent TCP connection per
receiver: discrete power on/off, volume, mute, inputs (the same command names the stock Harmony
configuration uses), and **live device state** back to Harmony-NG (power, volume, mute and input,
including changes made from the receiver's own remote or front panel).

## Requirements

- Harmony-NG 4.0.0 or later (Linux 6.18 Hub system).
- The receiver and the Hub on the same LAN.
- On the receiver, turn **Network Control / Network Standby** on (Onkyo: Setup > Hardware Setup >
  Network > Network Control: `On`). Without it the receiver is not reachable while in standby and
  cannot be powered on over the network.

## Setup

1. Install the plugin from the Harmony-NG marketplace and add a device from the
   **Onkyo / Pioneer / Integra AV receiver** template, or create a device with type
   `plugin:onkyo-eiscp` and the plugin `onkyo-eiscp`.
2. Enter the receiver's IP address (or host name) and, if changed, the port (default `60128`).
   On a receiver with 0.5 dB volume steps (eISCP `MVL` `00`–`C8`), set **Volume Scale** to `200`;
   otherwise the plugin switches to that scale the first time the receiver reports a volume
   above `64` hex.
3. To see live state in the Hub (devices list, remote, smart startup): open the device's settings
   and set **State source** to **Plugin** (API: `"stateSource": "plugin"` in `device-save`).
   The plugin reports state only for devices whose state source is `plugin` (read from the
   Hub's `devices.json`, at start and when the file changes); it controls every receiver of the
   plugin either way.

## Commands

| Command | eISCP | Notes |
| --- | --- | --- |
| `PowerOn` / `PowerOff` | `PWR01` / `PWR00` | Discrete; works in network standby when Network Control is on |
| `PowerToggle` | `PWR00` / `PWR01` | Uses the known power state, which a `PWR` sent updates at once (a second toggle turns it back); if not known yet, asks with `PWRQSTN` and sends the opposite when the answer arrives, once for an odd number of toggles by then, not at all for an even one (within 3 s; no answer or `N/A` sends nothing) |
| `VolumeUp` / `VolumeDown` | `MVLUP` / `MVLDOWN` | Repeat while a key is held |
| `Volume` | `MVLxx` | Range 0–100, the same fraction as the reported volume: hex `00`–`64` as is, or `00`–`C8` (value × 2) on 0.5 dB-step receivers |
| `Mute`, `MuteToggle`, `VolumeMute`, `AudioMutingToggle` | `AMTTG` | Toggle |
| `MuteOn` / `MuteOff`, `AudioMutingOn` / `AudioMutingOff` | `AMT01` / `AMT00` | Discrete |
| `InputBd/Dvd` | `SLI10` | |
| `InputVcr/Dvr` | `SLI00` | |
| `InputCbl/Sat`, `InputCable` | `SLI01` | |
| `InputGame` | `SLI02` | |
| `InputAux` / `InputAux2` | `SLI03` / `SLI04` | |
| `InputPc` | `SLI05` | |
| `InputStrmBox` | `SLI11` | |
| `InputTV` | `SLI12` | Newer models |
| `InputTape` / `InputPhono` | `SLI20` / `SLI22` | |
| `InputTv/Cd` | `SLI23` | |
| `InputFm` / `InputAm` / `InputTuner` | `SLI24` / `SLI25` / `SLI24` | |
| `InputMusicServer` | `SLI27` | |
| `InputInternetRadio` | `SLI28` | |
| `InputUsb` | `SLI29` | |
| `InputNet`, `InputNetwork` | `SLI2B` | |
| `InputPort` | `SLI2C` | |
| `InputBluetooth` | `SLI2E` | |
| `Setup` (`Menu`), `QuickMenu` | `OSDMENU`, `OSDQUICK` | The receiver's own on-screen menus |
| `DirectionUp` / `DirectionDown` / `DirectionLeft` / `DirectionRight` | `OSDUP` / `OSDDOWN` / `OSDLEFT` / `OSDRIGHT` | Repeat while a key is held |
| `Enter` (`Select`), `Return` (`Back`, `Exit`) | `OSDENTER`, `OSDEXIT` | |
| `ListenModeUp` / `ListenModeDown` | `LMDUP` / `LMDDOWN` | Next or previous listening mode |
| `ModeMovie` / `ModeMusic` / `ModeGame` | `LMDMOVIE` / `LMDMUSIC` / `LMDGAME` | Again: the next mode of that group |
| `ModeStereo`, `ModeDirect`, `ModeSurround`, `ModeAllChStereo` | `LMD00`, `LMD01`, `LMD02`, `LMD0C` | |
| `ListenModeStraight`, `ListenModeDolbyPLIIxMovie`, `ListenModeDTSNeo6Cinema`, `ListenModeTheaterDimensional`, `ListenModeMono`, `ListeningModeFullMono` | `LMD40`, `LMD80`, `LMD82`, `LMD0D`, `LMD0F`, `LMD13` | On newer models `LMD80` is Dolby Atmos / Dolby Surround and `LMD82` DTS:X / Neural:X |
| `ListeningModeOrchestra`, `ListeningModeUnplugged`, `ListeningModeStudioMix`, `ListeningModeTVLogic` | `LMD08`, `LMD09`, `LMD0A`, `LMD0B` | |
| `ListeningModeGameRPG`, `ListeningModeGameAction`, `ListeningModeGameRock`, `ListeningModeGameSports` | `LMD03`, `LMD05`, `LMD06`, `LMD0E` | |
| `eiscp:<MSG>` | `<MSG>` | Raw eISCP message, e.g. `eiscp:DIMDIM` (display dimmer). Printable ASCII, 3–48 chars. Add such a command in the device editor with keyCode `PLUGIN:onkyo-eiscp:eiscp:DIMDIM`. |

Which listening modes are there depends on the model, the speakers and the sound that plays: the
receiver ignores one it cannot use, and the plugin still answers ok. The menu, the arrows and the
modes are not part of the reported state.

The commands keep the stock Harmony names (`InputBd/Dvd`, `InputTv/Cd`, `Setup`, ...), so activities
migrated from the stock Hub find the same commands.

## State reporting

For every receiver of this plugin whose state source is `plugin` (other receivers are controlled
but left out of the reports, as the Hub would refuse their entries), the plugin reports:

- `available`: whether the TCP connection to the receiver is up;
- `power`: `on` / `off` from `PWR`, `unknown` until known or while unreachable (never invented);
- `volume`: 0–1 from `MVL` (the receiver's scale: hex `00`–`64` divided by 100, or `00`–`C8`
  divided by 200 on 0.5 dB-step receivers);
- `muted`: from `AMT`;
- `volumeText`: the number on the receiver's display (`35`, `45.5` on 0.5 dB-step receivers);
- `signal`: the incoming audio format from `IFA`, such as `Dolby D+ 5.1` or `PCM 2.0`; the input's
  name (`Analog`) without a digital format;
- `soundMode`: the listening mode from `IFA`, such as `Stereo` or `TV Logic`. These three are left
  out when the receiver does not tell them, and a Hub without the capability `device_state_audio`
  ignores them;
- `input`: the input under the name it has on the receiver (renamed there to `Apple TV`, it is
  reported so), or its eISCP name (`STRM BOX`) when the receiver does not tell. When the device has
  an input list on the Hub, the name is the one of the list instead: the entry whose command
  selects the input, whatever you call it, else an entry with the receiver's name or the eISCP
  name (without case and punctuation, e.g. `TV/CD`, `Game`); omitted when there is none.

The receiver's names come from its description of itself (`NRIQSTN`), asked on connect and every
10 minutes. The names of the commands (`InputStrmBox`) do not change.

It queries `PWR`, `AMT`, `MVL`, `SLI` and `IFA` on connect and every 15 s (`IFA` also 1.5 s after the
input, the power or the listening mode changes), follows the receiver's own
notifications, sends a report at least every 25 s, and coalesces changes (at most one report a
second). All state is kept in RAM only; nothing is written to flash. Up to 8 receivers are
supported by one plugin process.

On a Hub that sends plugin events (`command_sent`, `config_changed`) it also notices commands that do
not go through it, such as an infrared one:

- After a power or input command the state is asked 1 s later, and reported once also when it stayed the
  same, so a `verified` step can send an infrared command again that the receiver did not take. A
  receiver that does not answer that question for 4 s is connected again.
- After any command but a power off, a receiver that is off the network is retried every 3 s for 90 s.
- A changed device list is read at once.

## Tests

The host tests run without a Hub: a fake eISCP receiver, a fake Hub plugin socket and a state
socket.

```bash
gcc -Wall -Werror -Wno-unused-function -Icommon onkyo-eiscp/test_onkyo_eiscp.c -o /tmp/test_onkyo && /tmp/test_onkyo
gcc -Wall -Werror -Icommon onkyo-eiscp/onkyo_eiscp.c -o /tmp/onkyo_eiscp
python3 onkyo-eiscp/test_fake_onkyo.py /tmp/onkyo_eiscp /tmp/onkyo_eiscp_e2e
```

or through `scripts/run_host_tests.sh`.

## Limits

- Zone 2 is not controlled (Zone 1 only).
- The receiver's own volume scale is reported as a 0–1 fraction (hex `00`–`64` ÷ 100, or
  `00`–`C8` ÷ 200). Until a 0.5 dB-step receiver reports a value above `64` hex, it is read on the
  0–100 scale unless **Volume Scale** is set to `200`.
- Power on over the network needs Network Control / Network Standby enabled on the receiver; if
  the receiver drops off the network in standby, the plugin reports it unavailable (`unknown`).
  Connections are made without blocking the plugin, so such a receiver delays no command to
  another one; it is retried every 3 s, then less often (up to once a minute) while it keeps
  failing, and at once when a command is sent to it (the command waits up to 1.2 s for the
  connection). An infrared command keeps the 3 s on a Hub with plugin events (see above). A host name is resolved when connecting; an IP address needs no lookup.
- Sending never waits either: a receiver that stops reading (a half-open connection) keeps its
  unsent packets for up to 2 s, then the connection is closed and made again.
