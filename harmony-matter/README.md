# Matter bridge (Apple Home, Google Home)

Shows the Hub's activities in Apple Home and Google Home as Matter on/off devices, and the
remote's smart-home keys as Matter buttons. All of it stays on the local network: no cloud, no
Home Assistant, no other computer.

- **Activities**: each one is an outlet with the activity's name. On starts the activity, Off
  powers the Hub's activity off, and a change made with the remote shows up in the Home app.
- **Smart-home keys** (Harmony Companion, Elite, Ultimate Home): Light 1, Light 2, Plug 1, Plug 2,
  Dimmer + and Dimmer − are six buttons. A single, double or long press can each run something
  in Apple Home.

It needs Harmony-NG 4.0.0 or newer, and a Matter controller at home (Apple TV or HomePod, or a
Google Nest device with Matter).

## Add it to a Home app

1. Install the plugin. It turns on the Hub's IPv6, which Matter needs.
2. In the Hub's web app open the plugin's pairing dialog and press **Show pairing code**. The
   code works for 15 minutes; press again for another 15. A newer Harmony-NG also shows a QR
   code to scan.
3. **Apple Home**: **+** › **Add Accessory** › **More options**, choose the bridge and type the
   code. Apple calls it an uncertified accessory: choose **Add Anyway**.

**Google Home** takes an uncertified bridge only from an account that declares it. In the
[Google Home Developer Console](https://console.home.google.com) create a project with a Matter
integration: type Control Bridge, vendor ID `0xFFF1`, product ID `0x8001`. Then in the Google Home
app: **+** › **Device** › **Matter-enabled device**, and the code.

**A second app**: once the bridge is in a home, the first app gives the code for the next one. In
Apple Home that is **Turn On Pairing Mode** in the bridge's settings.

## The smart-home keys

When a paired remote has these keys, the plugin adds a "Matter buttons" device to the Hub and binds
each free key to it, for every activity and for Off. A key you bound to something else is never
changed. Any other key can be bound to that device's `Button1` ... `Button7` commands.

## Configuration

`/data/harmony/plugin-data/harmony-matter/config.toml`, written on the first start. The pairings are
in the same folder: updates keep it, uninstalling the plugin deletes it.

```toml
device_type = "plug"                    # or "light"
buttons = ["Lights", "Curtain"]         # the buttons' names; default: the keys' labels
remote_keys = true                      # false: do not set up the remote's keys

[[hub]]
label = "This hub"
host = "127.0.0.1"
```

One bridge can also serve a second Hub: another `[[hub]]` with its address, and
`token = { file = "/path/to/token" }` when it has a login. An activity name that both Hubs have gets
the label in front.

## What it opens on the network

The bridge listens on UDP 5540 (Matter) and 5353 (mDNS). With IPv6 on, the Hub can have a global
address, and its kernel has no firewall: where the router lets incoming IPv6 through, port 5540 can
be reached from the internet. Nothing can be controlled there without the keys of a home the bridge
is in, and adding it to one takes the pairing code. If your router does not filter incoming IPv6,
block UDP 5540. Harmony-NG's web app, API and SSH stay on IPv4.

## Limits

- It uses the Matter test vendor ID (`0xFFF1`) and is not certified.
- It takes about 2.3 MB of memory on a 64 MB Hub. It has not been tried on a 32 MB Hub.
- Tried with Apple Home and Google Home. Alexa and SmartThings have not been tried.
- Matter has no on/off device for "an activity", so they show up as outlets (or lights).

## Build

This plugin is written in Rust, on [rs-matter](https://github.com/project-chip/rs-matter), and
differs from the C plugins in this repository:

- **Static, about 2 MB** (880 KB packed), over the 500 KB guideline and under the Hub's 1 MiB
  archive limit. The Matter protocol and its cryptography are most of it. One static binary serves
  both Hub platforms.
- **Not committed**: CI builds it from the source and `Cargo.lock` for every release. A development
  install that pulls files from the repository therefore does not work: upload the archive from
  `dist/`.

`build.sh` lists what a Hub build needs: Bootlin's `mips32--musl--stable-2025.08-1` toolchain in
`MATTER_TOOLCHAIN_BIN`, and the pinned nightly with `rust-src`, because Rust has no prebuilt
standard library for the Hub's CPU. The `linux-*` builds need stable Rust and `rustup target add`
for the platform's musl target. `../build_plugins.sh` runs it when these are there, and leaves the
plugin out with a note when they are not.

## Tests

`cargo test` runs the unit tests. `test_fake_hub.py` runs the plugin against a fake Hub (HTTP API and
event stream): key setup, pairing dialog, key presses, a changed activity list, restarts. The Matter
side of it needs a machine with IPv6. `scripts/run_host_tests.sh` runs both.

## License

MIT or Apache-2.0, at your option. Not affiliated with Logitech or the Connectivity Standards
Alliance.
