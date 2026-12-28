# Plugin Template

A working plugin to copy: `my_plugin.c` sends one HTTP POST per key to a device, with the three
kinds of command a plugin has (one-shot, repeating, Wake-on-LAN fallback), a pairing button and an
event of the Hub.
CI builds and tests it with the other plugins, so it stays correct.

## Make your own plugin

1. Copy the folder: `cp -r template my-device`. Rename `my_plugin.c`, and in it set `ID` to the
   folder name (the plugin id: letters, digits, `-`, `_`).
2. Rename `manifest.template.json` to `manifest.json` (named so that the release workflow and
   `repository.json` skip the template) and edit it: `id`, `name`, `entrypoint` (`bin/<binary>`), `files`, the device's
   `config_fields` and `default_commands` (keyCode `PLUGIN:<id>:<command>`). Remove `pairing`
   when the device needs none, and `events` when the plugin needs to know nothing else from the Hub.
   A command that takes a number gets `"range": [min, max]` and
   reads `m.value`.
3. Replace `send_key()` with your device's protocol. The shared headers in `../common/`:

   | Header | What it has |
   |---|---|
   | `plugin.h` | socket (`plg_open`, `plg_recv`), datagram fields (`plg_parse`, `plg_json_str`), one-shot check (`plg_once`), pairing answer (`plg_status`), state dir (`plg_data_dir`), files, TCP, plain HTTP, base64 |
   | `events.h` | events of the Hub: tells them from commands (`plg_event`), whether a list such as `linkedTo` or `files` has a value (`plg_json_has`), whether this Hub sends one (`plg_event_on`) |
   | `wol.h` | Wake-on-LAN (`wol_wake`), the device's MAC from the ARP table (`wol_learn` while it is on) |
   | `tls.h` | TLS client with the device's key pinned on first use (needs `"requires_libs": ["libbearssl.so.0"]`) |
   | `samsung_ipc.h` | Samsung IP Control (JSON-RPC over TLS) of TVs and soundbars, without waiting: a request runs inside the `poll()` loop |
   | `ws.h` | WebSocket client over TCP or TLS, ping check of an idle link (`ws_alive`) |
   | `upnp_volume.h` | volume and mute of a UPnP media renderer, without waiting; searching for devices (`ssdp_search`) |
   | `net_up.h` | whether the Hub's own network is up (`net_up`): a device that does not answer is then not off |
   | `hub_devices.h` | the Hub's device list with each device's settings (`inv_start`, `inv_step`), its inputs with `#define HUB_INPUTS`, state reports (`hub_state_add`, `hub_state_send`) |

   Examples: `sony-bravia` (HTTP), `samsung-tv` (WebSocket over TLS, held keys, confirm pairing),
   `lg-webos` (two WebSockets), `wol` (listen pairing with a host).
4. Add it to `build_plugins.sh`: `build_c my-device my_device.c my_device` (TLS: add
   `"$BEARSSL_LINK"`), and to the packaging list. Add its test to `scripts/run_host_tests.sh`:
   `build_tv my-device my_device.c test_my_device.py`. A test that needs its own lines goes into
   `if mine my-device; then ... fi`, so that CI runs it on one of its machines. When it takes longer than
   about 10 s, add its time to `scripts/host_test_times.txt`.
5. Test against a fake device: `test_my_plugin.py` (Python, `scripts/fake_ws.py` has the Plugin
   helper and a fake WebSocket/TLS server).
6. Run `./build_plugins.sh` and commit the rebuilt `*/bin/` files with the change (CI fails when
   they differ from its build). Open a pull request. Bump `version` to release a change.

## Rules of the Hub

- Stay in the foreground: the Hub starts the binary, restarts it when it exits (not with
  `"on_demand": true`), stops it with SIGTERM. No fork into the background, no pid file.
- A plugin for occasional one-shot commands (a wake) can set `"on_demand": true` in
  `manifest.json`: the Hub starts it for each command or pairing. Leave the event loop after that
  one when `plg_is_on_demand()` is 1, and keep the loop when it is 0 (an older Hub runs the plugin
  all the time). Not together with `"events"`: the Hub refuses such a manifest.
- One `poll()` loop is the smallest design (threads work on the Linux 6.18 Hub system, but
  every thread costs RAM). Network calls with short timeouts: the socket queue fills while the
  plugin waits.
- Keep `"platform": "v4-time64"` in `manifest.json` (the Hub's C library; the Linux builds get their own):
  without it a Hub refuses a dev install. Set `"min_harmony_version": "4.0.1"` or newer: older ones do not
  check the platform, and would install a plugin that cannot start.
- State that must survive an update in `plg_data_dir()` (`/data/harmony/plugin-data/<id>`):
  it is flash, write only what changed (`plg_write_file` does). Runtime files in `/tmp/plugins`.
- A remote button sends press, repeats and release: act once for one-shot commands, release a
  key held on the device when no repeat or release came for 600 ms (`PLG_HOLD_DEADLINE_MS`).
- Events (`"events"` in the manifest) come on the same socket as commands: ask `plg_event()` before
  `plg_parse()`, and receive into 4096 bytes. An event is a hint and can get lost, so keep a slow
  poll. Answer it by reading the device for a short time, never with a command. A Hub without
  `plugin_events` sends none and `plg_event_on()` is 0.

The full guide: [docs/PLUGINS.md](https://github.com/Harmony-NG/harmony-ng/blob/main/docs/PLUGINS.md).
