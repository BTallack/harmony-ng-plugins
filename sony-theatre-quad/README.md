# Sony BRAVIA Theatre Quad (`sony-theatre-quad`)

Controls the **Sony BRAVIA Theatre Quad (HT-A9M2)** over the local network, through its control port (TCP 33336).
It needs no cloud service and no Sony account. Other Sony models are not supported or tested; for receivers and
soundbars with Sony's Audio Control API, see [`sony-audio`](../sony-audio/README.md).

| Command | What it does |
| --- | --- |
| `PowerOn`, `PowerOff` | Turn the Quad on or off, no toggle |
| `VolumeUp`, `VolumeDown` | One step, repeated while the key is held |
| `Volume` | Sets the volume, 0 to 100 |
| `InputTV` | Selects the TV (eARC) connection |
| `InputHDMI` | Selects the HDMI In connection |

## Requirements

- Harmony-NG 4.1.0 or later.
- The Quad on the same network as the Hub, best with a fixed IP address (a DHCP reservation in the router).
- **External control** turned on in Sony's BRAVIA Connect app: **Settings**, **Network settings**.

## Set up the device

1. Add a device of the type **Sony BRAVIA Theatre Quad** and enter its IP address or host name. Leave the port at
   33336.
2. Set **Where its state comes from** to **Its plugin reports it**. Without this, Harmony-NG shows no real state.
3. Under **Inputs**, add both inputs, with names of your choice: one with the command `InputTV`, one with
   `InputHDMI`.
4. Power settings: **Automatic**, **Keep powered on** off, warm-up time 1500 ms.

Everything connected to the TV comes in through **TV (eARC)**. **HDMI** is only the device on the Quad's own HDMI
input.

In an activity, let Harmony-NG turn the Quad on: add the Quad as a device, without a `PowerOn` step or a delay of
your own. Then add `InputHDMI` as a step that is done **once the device confirms it**.

## How commands behave

- A command succeeds only when a fresh read shows its result. The Quad also acknowledges commands that it ignores,
  so its `ACK` is never taken as proof.
- Commands are carried out one by one. An input behind a `PowerOn` waits for the start and then 1 second more,
  because the Quad often selects TV by itself when it starts.
- `PowerOn` keeps trying for 15 seconds, `PowerOff` for 10 seconds and an input for 4.5 seconds, also over a new
  connection. The Hub listens 5 seconds for a reply; the reported state still shows a later result.
- Inputs and volume never wake the Quad: in standby they fail with `device is in standby`.
- A later input replaces a different one that is still waiting. `PowerOff` cancels waiting inputs and volume steps.
- Off is reported only when a read confirmed it. The input is empty in standby, during a start, and for other
  sources such as Spotify, Bluetooth and AirPlay.

## Known limitations

- Not tested on real hardware: long unattended use, HDMI-CEC changing the power or input, `PowerOff` during a longer
  network outage, a start after a long standby, and the `Volume` command.
- After an outage of over 10 seconds, `PowerOff` has given up and the Quad stays on.
- A start of over 15 seconds: `PowerOn` fails.
- State is sent at most once every 1.1 seconds. After a long outage it can take about a minute to connect again.
- At most 4 Quads per Hub, and 8 waiting commands per Quad.
- The control port has no authentication or encryption: with External control on, any device on the network can
  control the Quad. Never open port 33336 to the internet.

## Tests and attribution

Version 0.1.2 was tested on a real Hub (Harmony-NG 4.1.0, `v4-time64`) and Quad. Version 0.1.3 has the same plugin
code, moved into this repository. `test_fake_quad.py` tests it against a fake Quad.

Copyright (c) 2026 pimw1, MIT licence. The JSON reader is from [`onkyo-eiscp`](../onkyo-eiscp/) (by rylos), under
this repository's [LICENSE](../LICENSE). The
[bravia-quad-homeassistant](https://github.com/steamEngineer/bravia-quad-homeassistant) project (MIT) was the
reference for Sony's protocol; no code was copied from it.
