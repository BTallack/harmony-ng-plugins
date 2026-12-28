# Harmony-NG Official Community Plugins

Official plugins repository for [**Harmony-NG**](https://github.com/Harmony-NG/harmony-ng).

This repository contains official reference plugins, curated device templates, packaging tools, and the master `repository.json` catalog served to the Harmony Hub Marketplace.

---

## Included Reference Plugins

| Plugin | ID | Description | Device Type | Author |
| :--- | :--- | :--- | :--- | :--- |
| **[OpenWebif for Enigma2](openwebif/README.md)** | `openwebif` | Control Enigma2 receivers over local HTTP with optional Basic authentication. | `enigma2` | [@maximiliansr](https://github.com/maximiliansr) |
| **[Roku ECP Controller](roku-ecp/README.md)** | `roku-ecp` | Control Roku streaming devices and Roku TVs over local Wi-Fi via External Control Protocol (ECP). | `roku` | [@iranl](https://github.com/iranl) |
| **[PlayStation 5 BT Wake](ps5-wake/README.md)** | `ps5-wake` | Wake PlayStation 4 / PlayStation 5 consoles over Bluetooth using DualSense / DualShock emulation. | `ps5` | [@iranl](https://github.com/iranl) |
| **[PlayStation 5 Remote Play](ps5-remote/README.md)** | `ps5-remote` | Control PS5 consoles over LAN (PIN pairing, DualSense holds, wake/rest, OSK typing, liberation macro). | `ps5` | [@iranl](https://github.com/iranl) |
| **[PlayStation 5 (AVA1)](ps5-ava/README.md)** | `ps5-ava` | Control jailbroken PS5 consoles running `ps5upload` over AVA1 (6-digit CPace pairing, direct PPSA launch, app kill/suspend, Standby/Shutdown). | `ps5` | [@iranl](https://github.com/iranl) |
| **[Nintendo Switch 2 BT Wake](switch2-wake/README.md)** | `switch2-wake` | Wake a Nintendo Switch 2 from sleep with the Bluetooth LE wake advertisement of a paired Joy-Con 2 / Pro Controller 2. | `switch2` | [@iranl](https://github.com/iranl) |
| **[Android TV Remote](android-tv/README.md)** | `android-tv` | Send directional, media, and navigation commands to Android TV and Google TV devices over local network. | `androidtv` | [@iranl](https://github.com/iranl) |
| **[Samsung Smart TV (Tizen)](samsung-tv/README.md)** | `samsung-tv` | Samsung TVs from 2016: every key with holds, apps, text, power state, Wake-on-LAN. Allow-on-TV pairing. | `samsungtv` | [@iranl](https://github.com/iranl) |
| **[Samsung Soundbar](samsung-soundbar/README.md)** | `samsung-soundbar` | Samsung Wi-Fi soundbars over the local network: power, volume, inputs, sound modes, equalizer and state, as far as the model offers them. Older models such as the HW-Q90R, and 2024 and later models with IP control (untested). | `samsungsoundbar` | [@alexdelprete](https://github.com/alexdelprete) |
| **[LG webOS TV](lg-webos/README.md)** | `lg-webos` | LG TVs from 2014: buttons, volume, inputs, apps, text, power, Wake-on-LAN. Accept-on-TV pairing. | `lgwebos` | [@iranl](https://github.com/iranl) |
| **[Sony Bravia TV](sony-bravia/README.md)** | `sony-bravia` | Sony Bravia TVs from 2013 over IP control with a pre-shared key: IRCC keys, power, inputs, volume. | `sonybravia` | [@iranl](https://github.com/iranl) |
| **[Sony Audio Receiver (AVR)](sony-audio/README.md)** | `sony-audio` | Sony AV receivers (STR-AN1000, STR-AZ, STR-DN) over the Audio Control API (TCP 10000): discrete power, volume, mute, slider, inputs, sound fields, multi-zone, and live two-way state. | `sonyaudio` | [@avias8](https://github.com/avias8) |
| **[Sony BRAVIA Theatre Quad](sony-theatre-quad/README.md)** | `sony-theatre-quad` | Sony BRAVIA Theatre Quad (HT-A9M2) over its local control port (TCP 33336): discrete power, volume, TV (eARC) and HDMI input, each confirmed by a read, and live power, volume and input state. | `sony_theatre_quad` | [@pimw1](https://github.com/pimw1) |
| **[Onkyo / Pioneer / Integra AV Receiver (eISCP)](onkyo-eiscp/README.md)** | `onkyo-eiscp` | Onkyo, Pioneer (2016 and later) and Integra AV receivers over eISCP (TCP 60128): discrete power, volume, mute, inputs, and live power, volume, mute and input state. | `onkyo` | [@rylos](https://github.com/rylos) |
| **[Yamaha MusicCast Receiver](yamaha-musiccast/README.md)** | `yamaha-musiccast` | Yamaha MusicCast receivers, soundbars, and speakers over YXC JSON REST with native UDP push events, NetUSB playback state, multi-zone, Wake-on-LAN, and SSDP discovery. | `yamahamusiccast` | [@avias8](https://github.com/avias8) |
| **[Denon / Marantz AV Receiver](denon-avr/README.md)** | `denon-avr` | Denon and Marantz AV receivers (AVR-S/X, AVC-X, DRA, NR/SR/Cinema/AV): persistent Telnet push state (TCP 23) with HTTP XML fallback (8080/80), Wake-on-LAN, multi-zone, and SSDP discovery. | `denonavr` | [@avias8](https://github.com/avias8) |
| **[Wake-on-LAN](wol/README.md)** | `wol` | Wake PCs, NAS, TVs and consoles: a Wake-on-LAN device, or `PLUGIN:wol:<MAC>` on any device. Find MAC from the IP. | `wol` | [@iranl](https://github.com/iranl) |
| **[PS3 Blu-ray remote](ps3-bd-remote/README.md)** | `ps3-bd-remote` | Use a Sony PS3 Blu-ray remote as a Hub input over Bluetooth. Data only (`manifest.json`), every Hub platform. | remote | [@avias8](https://github.com/avias8) |
| **[PlayStation 3 (BD remote)](ps3/README.md)** | `ps3` | Control a PlayStation 3 over Bluetooth: the Hub pairs as Sony's BD Remote Control. With `ps3-bd-remote`, a BD remote drives the PS3 key for key. Data only, every Hub platform. | `ps3` | [@avias8](https://github.com/avias8) |
| **[Apple TV (Companion Link)](apple-tv/README.md)** | `apple-tv` | Apple TV HD & 4K (tvOS 13+): remote keys with holds, apps, power, Wake-on-LAN. 4-digit PIN pairing & mDNS port discovery. | `appletv` | [@iranl](https://github.com/iranl) |
| **[Sonos (UPnP)](sonos-upnp/README.md)** | `sonos-upnp` | Sonos speakers (S1 and S2) over local UPnP: volume that ramps while the key is held, rooms by name with group routing, My Sonos favourites, line-in and TV, grouping, play modes, sleep timer, sound settings. | `sonos` | [@BTallack](https://github.com/BTallack) |
| **[Music Assistant](music-assistant/README.md)** | `music-assistant` | Any Music Assistant player: play, pause, skip, seek, volume that ramps while the key is held, and state reports. Play resumes after a long pause. | `musicassistant` | [@BTallack](https://github.com/BTallack) |
| **[Roon](roon/README.md)** | `roon` | Any Roon zone over the Roon API: play, pause, stop, skip, seek, shuffle, repeat, Roon Radio, and state for the Hub with title, artist, album and time. No volume. | `roon` | [@guyp2k](https://github.com/guyp2k) |
| **[Lyrion Music Server](lyrion/README.md)** | `lyrion` | Any player of Lyrion Music Server (LMS, Squeezebox): play, pause, stop, skip, seek, shuffle, repeat, and state for the Hub with title, artist, album and time. No volume. | `lyrion` | [@guyp2k](https://github.com/guyp2k) |
| **[Amazon Fire TV Remote](fire-tv/README.md)** | `fire-tv` | Fire TV sticks, cubes and Fire TV Edition sets (Insignia, Toshiba, ...) over the local remote service: 4-digit PIN pairing, navigation, playback, apps, text, wake (experimental; replaces `insignia-fire-tv`, see [`fire-tv/README.md`](fire-tv/README.md) to move). | `firetv` | [@iranl](https://github.com/iranl) |
| **[Android ADB Remote](android-adb/README.md)** | `android-adb` | Android TV, Google TV, Fire TV and other Android devices over ADB (TCP port 5555): keys, long presses, apps, text, shell, Wake-on-LAN. Allow-on-device pairing (experimental). | `androidadb` | [@iranl](https://github.com/iranl) |
| **[Sky Q](sky-q/README.md)** | `sky-q` | Sky Q receivers (DE/UK) over the local network: remote keys (TCP 49160) and discrete PowerOn/PowerOff from the box's standby state (port 9006), power state for the Hub. | `sky_q` | [@derFrink](https://github.com/derFrink) |
| **[WiiM / LinkPlay](wiim/README.md)** | `wiim` | WiiM streamers and speakers and other LinkPlay devices over the local HTTP API (HTTPS): play, pause, skip, volume that steps while the key is held, mute, presets 1-12, inputs, state for the Hub (playing, volume, mute, source). | `wiim` | [@derFrink](https://github.com/derFrink) |
| **[Eversolo](eversolo/README.md)** | `eversolo` | Eversolo streamers (DMP-A6, DMP-A8 Gen 2, DMP-A10; other models untested) over the local HTTP API: Wake-on-LAN and power off, play, pause, skip, volume keys, mute, inputs, screen, navigation keys, state for the Hub (playing, volume, mute, input). | `eversolo` | [@guyp2k](https://github.com/guyp2k) |
| **[MantelMount MM860 (UDP)](mantelmount-udp/README.md)** | `mantelmount-udp` | MantelMount MM860 TV mounts over the local network (UDP port 81): recall Home and saved positions M1-M9, jog, save positions. | `mantelmount` | [@shiftylilbastrd](https://github.com/shiftylilbastrd) |
| **[Xbox](xbox/README.md)** | `xbox` | Xbox consoles over the local network, without an account: on or off for the Hub, the running app and media keys. Power and the controller buttons stay on infrared. | `xbox` | [@alexdelprete](https://github.com/alexdelprete) |
| **[HDMI-CEC](hdmi-cec/README.md)** | `hdmi-cec` | TVs, receivers and players over the HDMI port of a Raspberry Pi or other Linux system running harmony-ng (not a Hub): power with real power state, inputs by HDMI address, one-step volume with the receiver's real volume, navigation keys. | `hdmicec` | [@dwglazer](https://github.com/dwglazer) |
| **[Matter bridge](harmony-matter/README.md)** | `harmony-matter` | The Hub's activities in Apple Home and Google Home as Matter on/off devices, and the smart-home keys of a Companion, Elite or Ultimate Home as Matter buttons, with no cloud (uncertified). | `matter-buttons` | [@avias8](https://github.com/avias8) |
| **[Weather](weather/README.md)** | `weather` | The weather of a town from [Open-Meteo](https://open-meteo.com) (no account), as device state: now, the next 6 hours, the next 5 days. For the Weather app on the touchscreen remotes. | `weather` | [@guyp2k](https://github.com/guyp2k) |

---

## Curated Device Templates

Ready-made combined device configurations for Harmony-NG ([`devices/index.json`](devices/index.json)). In the Hub Web UI, navigate to **Create New Appliance / Device > From template** to configure network control, plugins, and fallback transports without manual command entry.

| Template | ID | Description | Transports | Category |
| :--- | :--- | :--- | :--- | :--- |
| **Apple TV** | `apple-tv` | Apple TV HD and 4K over the network with the `apple-tv` Companion Link plugin (PIN pairing, apps, power, Wake-on-LAN). | Plugin, IR | `media` |
| **Denon / Marantz AV receiver** | `denon-avr` | Denon and Marantz AV receivers with the two-way `denon-avr` plugin (Telnet push + HTTP XML fallback + WoL), HTTP (port 8080), or IR. | Plugin, HTTP, IR | `receiver` |
| **Android TV / Google TV** | `android-tv` | Android TV and Google TV over LAN with `android-tv` (Remote v2) and optional `android-adb` fallback commands. | Plugin | `media` |
| **Amazon Fire TV** | `fire-tv` | Fire TV sticks, cubes and TVs with the `fire-tv` plugin, optional `android-adb` commands, and infrared for power and volume. | Plugin, IR | `media` |
| **Kodi Media Center** | `kodi` | Kodi media centers over JSON-RPC (HTTP, port 8080 by default) or Bluetooth. | HTTP, BT | `media` |
| **Onkyo / Pioneer / Integra AV receiver** | `onkyo-eiscp` | Onkyo, Pioneer (2016 and later), and Integra network receivers over eISCP (TCP port 60128). | TCP, IR | `receiver` |
| **Insignia Fire TV** | `insignia-fire-tv` | Insignia Fire TV Edition sets with the `fire-tv` plugin and learned infrared power, volume and inputs. | Plugin, IR | `tv` |
| **Samsung Smart TV (Tizen)** | `samsung-tv` | Samsung Tizen TVs with the `samsung-tv` plugin over the network, with IR fallback for HDMI 1-4 inputs. | IR, Plugin | `tv` |
| **Samsung Soundbar** | `samsung-soundbar` | Samsung Wi-Fi soundbars with the `samsung-soundbar` plugin, and learned infrared for the rest. | Plugin, IR | `speaker` |
| **Sonos Speaker** | `sonos` | Sonos speakers (S1 and S2) with the `sonos-upnp` plugin (rooms by name, groups, favourites), or plain HTTP commands. | Plugin, HTTP | `speaker` |
| **Sony Audio Receiver / Soundbar** | `sony-audio` | Two-way network control of Sony Audio Control API receivers, soundbars, and speakers with SSDP auto-discovery, API v1.0 fallback, and Wake-on-LAN. | Plugin, IR | `receiver` |
| **Sony Bravia TV** | `sony-bravia-ircc` | Sony Bravia TVs over IP control (IRCC remote codes and power with PSK), or with the `sony-bravia` plugin. | Plugin, HTTP, IR | `tv` |
| **Yamaha MusicCast** | `yamaha-musiccast` | Yamaha MusicCast receivers, soundbars, and speakers with the two-way `yamaha-musiccast` plugin (YXC REST + native UDP push events + WoL), HTTP, or IR. | Plugin, HTTP, IR | `receiver` |

See [`devices/README.md`](devices/README.md) for template schema specifications, field placeholders, and validation tools.

---

## Repository Structure

```text
.
├── repository.json              # Marketplace catalog (written by the release workflow)
├── devices/                     # Curated device templates (devices/*.json) and index.json
├── roku-ecp/                    # Roku Wi-Fi ECP plugin source & manifest
├── ps5-wake/                    # PS5 Bluetooth Wake plugin source & manifest
├── ps5-remote/                  # PS5 Remote Play plugin source, tests & manifest
├── switch2-wake/                # Switch 2 Bluetooth LE Wake plugin source, manifest & self-check
├── fire-tv/                     # Fire TV network remote and fake Fire TV test
├── android-adb/                 # ADB over TCP remote, self-check and fake device test
├── android-tv/                  # Android TV network controller source, manifest & tests
├── samsung-tv/ lg-webos/ sony-bravia/  # TV plugins, each with a test against a fake TV
├── samsung-soundbar/            # Samsung soundbar plugin, tests against a fake soundbar
├── sony-theatre-quad/           # Sony BRAVIA Theatre Quad plugin, test against a fake Quad
├── apple-tv/                    # Apple TV Companion Link plugin source, manifest & tests
├── ps3-bd-remote/               # PS3 Blu-ray remote: a data-only remote plugin (manifest only)
├── ps3/                         # PlayStation 3 over Bluetooth: a data-only output plugin (manifest only)
├── sonos-upnp/                  # Sonos UPnP plugin source, manifest & test against a fake Sonos
├── sky-q/                       # Sky Q network remote, discrete power, mock box test
├── wiim/                        # WiiM / LinkPlay HTTP API plugin, test against a fake WiiM
├── eversolo/                    # Eversolo HTTP API plugin, test against a fake Eversolo
├── music-assistant/             # Music Assistant plugin source, manifest & test against a fake server
├── roon/                        # Roon API plugin source, manifest & test against a fake Roon Server
├── lyrion/                      # Lyrion Music Server plugin source, manifest & test against a fake server
├── mantelmount-udp/             # MantelMount MM860 UDP plugin, test against a fake mount
├── xbox/                        # Xbox state, app and media keys (SmartGlass), self-check and fake console test
├── hdmi-cec/                    # HDMI-CEC plugin (Linux only), test against a fake CEC bus
├── wol/                         # Wake-on-LAN plugin
├── harmony-matter/              # Matter bridge (Rust), test against a fake Hub
├── weather/                     # Weather from Open-Meteo for the remotes' Weather app, test against a fake Open-Meteo
├── common/                      # Shared headers: plugin.h, events.h, wol.h, tls.h (Hub BearSSL), ws.h, hub_devices.h, net_up.h,
│                                #   samsung_ipc.h, upnp_volume.h
├── template/                    # A plugin to copy (built and tested by CI, never released)
├── build_plugins.sh             # Builds every plugin for the Hub and packages dist/*.tar.gz
├── scripts/
│   ├── gen_repository.py        # repository.json from the manifests + archive SHA-256s
│   ├── device_templates.py      # Checks templates and builds devices/index.json
│   ├── check_bd_plugins.py      # the BD Remote input and PS3 output plugins share one code space
│   ├── bearssl_exports.txt      # Names the Hub's libbearssl.so.0 exports (copy of the firmware's)
│   ├── fake_ws.py               # Fake WebSocket/TLS device and plugin helpers for the tests
│   ├── publish_releases.py      # Releases new plugin versions (release.yml)
│   ├── publish_index.sh         # Pushes the new repository.json to main (release.yml)
│   ├── changed_plugins.py       # Which plugins a change needs built and tested (ci.yml)
│   ├── host_groups.sh           # Deals the host tests to the CI machines (host_test_times.txt)
│   └── run_host_tests.sh        # Host tests (every plugin against a fake device)
└── .github/workflows/
    ├── ci.yml                   # Build + host tests on every pull request and push to main
    └── release.yml              # Last job on main: releases new plugin versions, updates repository.json
```

## Building, Testing & Releasing

**Locally** (WSL/Linux, with a `harmony-hub-control` checkout next to this repo for the MIPS
toolchain and BearSSL, or `TOOLCHAIN_BIN` and `BEARSSL_DIR` set):

```bash
./build_plugins.sh                                   # dist/<id>-plugin-v4-time64.tar.gz + repository.json
BEARSSL_DIR=../harmony-hub-control/build/tmp/bearssl bash scripts/run_host_tests.sh
```

With `PLUGINS="wol xbox"` in front, both scripts take only these plugins (`build_plugins.sh` then leaves
`repository.json` as it is).

`harmony-matter` is written in Rust and needs more (see [its README](harmony-matter/README.md#build)); a
local build without that leaves it out. Its Hub binary is not committed.

The Hub build (`PLATFORM=v4-time64`, the default: Bootlin 2026.08-1, uClibc-ng 1.0.59 with 64-bit `time_t`)
puts the binaries in `<id>/bin/`. Those are committed: a dev install downloads the manifest and `bin/` of a plugin
straight from the repository. The manifest names the platform (`"platform": "v4-time64"`), because a Hub refuses
a plugin of another platform, or without one.

The older platform `v4` (Harmony-NG 3.x and the 4.0.0 betas) is no longer built. Its last releases stay in
`repository.json`, so those Hubs can still install them, but they get no newer ones. A new plugin version needs
Harmony-NG 4.0.1: `gen_repository.py` raises a lower minimum in `repository.json`.

For [harmony-ng-linux](https://github.com/Harmony-NG/harmony-ng-linux), `PLATFORM=linux-arm64` (or `linux-armhf`,
`linux-x86_64`) builds the plugins into `build/<platform>/` and `dist/<id>-plugin-<platform>.tar.gz`.
`build_plugins.sh` auto-selects a musl cross-compiler, GNU cross-compiler, or native `gcc` matching
the target architecture (override with `TOOLCHAIN_BIN`, `CROSS_PREFIX`, or `CC`/`AR`/`STRIP`/`READELF`),
and only needs BearSSL sources (`BEARSSL_DIR`). BearSSL is linked statically and `requires_libs` is
omitted from the packaged `manifest.json`, so Linux plugins do not require `libbearssl.so.0` on the
target host. With a musl toolchain, `-static` is enabled by default (`STATIC=1`) so the binaries run
on any Linux distribution with zero runtime shared-library dependencies (override with `STATIC=0|1`).

**CI** (`ci.yml`) runs the same on every pull request and push to `main`, and by hand for any other
branch that has this file (**Actions**, **Build & Test Plugins**, **Run workflow**). It builds and tests
only the plugins that the change needs (`scripts/changed_plugins.py`):

| Changed | Built and tested |
| --- | --- |
| files of a plugin, or its own lines in `build_plugins.sh` and `scripts/run_host_tests.sh` | that plugin, and the ones that use its files (`lyrion` uses `roon`'s, `samsung-soundbar` uses `samsung-tv`'s) |
| `devices/`, `scripts/host_test_times.txt` | no plugin, only the checks of the templates and scripts |
| only Markdown files | nothing |
| anything else (`common/`, the rest of the scripts, the workflows), or a run by hand | every plugin |

A push to `main` is compared with the last commit whose run succeeded.
The host tests run in up to six groups at the same time; with `HOST_GROUP=2 HOST_GROUPS=6` in
front, the local command above runs one of them. It fetches the Bootlin MIPS
uClibc toolchain of the Hub (pinned by SHA-256) and BearSSL (pinned commit), and uploads
the Hub archives as the `plugin-archives` artifact. Its `build-linux` job cross-compiles
`linux-arm64`, `linux-armhf`, and `linux-x86_64` with pinned Bootlin `2026.08-1` musl toolchains,
verifies every binary is statically linked for its architecture, and uploads
`plugin-archives-linux-{arm64,armhf,x86_64}`. It fails when the committed `*/bin/` files differ from
its Hub build (content or executable bit): a change to a plugin's source, a shared header in
`common/` or `build_plugins.sh` comes with the binaries `./build_plugins.sh` rebuilt (commit them,
not `repository.json`).

**Releases** (`release.yml`): bump `version` in a plugin's `manifest.json` and push to `main`
(or run `ci.yml` on `main` by hand). When everything passed, the last job of that CI run releases each
plugin version that has no release yet. It creates the release `<id>-v<version>` with the CI-built
`<id>-plugin-v4-time64.tar.gz` and `<id>-plugin-linux-{arm64,armhf,x86_64}.tar.gz` (an existing
release missing any of those archives gets them added). It then rewrites
`repository.json` from the published assets (download URL and SHA-256, which the Hub checks
before it installs) and commits it to `main`. A released version is never rebuilt: change the
version to publish a change.

---

## How to Create a Plugin

First check that a plugin is the right place. Values for one model (ports, payloads, IR codes, a
Bluetooth identity) go in a [device template](devices/README.md); code for one kind of device (a
protocol, pairing, state reports) goes in a plugin. When neither can do what a device needs, the
Hub gets a small generic change first: see
[Where a change belongs](https://github.com/Harmony-NG/harmony-ng/blob/main/docs/PLUGINS.md#where-a-change-belongs-core-template-or-plugin) in the Harmony-NG plugin guide.

Start from [`template/`](template/README.md): a working plugin on the shared headers in
`common/`, with its test. See the full [**Harmony-NG Plugin Architecture & Developer Guide**](https://github.com/Harmony-NG/harmony-ng/blob/main/docs/PLUGINS.md).

### 1. Requirements
- Atheros AR9330 MIPS 24Kc (big-endian) compatibility.
- Light footprint (< 500 KB unpacked).
- Zero flash wear (sockets and runtime files must use `/tmp/plugins/`).
- The manifest `entrypoint` is the binary itself. The Hub starts it, keeps it in the foreground and stops it (SIGTERM, then SIGKILL after 1 s): never daemonize, write no pid file. The socket path is `argv[1]` and `HARMONY_SOCKET`.
- Listen on UNIX domain datagram socket: `/tmp/plugins/<plugin_id>.sock`.
