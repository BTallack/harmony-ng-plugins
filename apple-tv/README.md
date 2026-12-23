# Apple TV Plugin for Harmony-NG

Native C daemon that controls **Apple TV HD and Apple TV 4K (tvOS 13 and later)** over the local network using Apple's **Companion Link** protocol (`_companion-link._tcp`).

## Features
- **mDNS ephemeral port discovery**: Automatically resolves the Apple TV's dynamic Companion TCP port (`_companion-link._tcp.local.`) from its configured IP or `.local` hostname, and re-discovers if the Apple TV reboots onto a new port. An optional manual `port` overrides mDNS for cross-subnet setups.
- **4-digit PIN pairing (`Pair-Setup`)**: Standard SRP-6a + Ed25519 pairing directly from the Harmony-NG Hub UI (`pin_display`), saving per-host credentials under `/data/harmony/plugin-data/apple-tv/` so multiple Apple TVs can be controlled independently.
- **Encrypted sessions (`Pair-Verify`)**: X25519 + Ed25519 + ChaCha20-Poly1305 encrypted OPACK frames (`E_OPACK`) using the Hub's shared `libbearssl.so.0`.
- **Held buttons**: D-pad, Select, Menu, Home, Volume, and Playback buttons send Companion press (`_hBtS = 1`) and release (`_hBtS = 2`) events with automatic 600 ms safety release if a release datagram is lost.
- **Power management & Wake-on-LAN**: `PowerOn` sends Companion `Wake` (with `wol_wake` fallback using a configured or ARP-learned MAC address), `PowerOff` sends `Sleep`, and `PowerToggle` checks `FetchAttentionState` before waking or sleeping.
- **Media Control**: discrete `Play` and `Pause` (`Stop` pauses) with Companion `_mcc`, so an activity's Play never pauses what is playing; `Play` falls back to the PlayPause toggle when nothing is playing. `SkipForward` / `SkipBackward` / `FastForward` / `Fwd` / `Rewind` / `Rev` skip 10 seconds (`SkipBy`), `NextTrack` / `Next` / `PreviousTrack` / `Previous` / `Prev` change tracks.
- **App Switcher**: `AppSwitcher` double-clicks Home in one go, as a double press of the Siri Remote's TV button.
- **Network pairing and remote keys** (Hubs with network device pairing): found on the network over mDNS, connected while an activity uses it, takes over the keys and activity steps of an infrared Apple TV it replaces, and maps the remote's keys (Menu opens Home, Exit goes back) with an App Switcher button on screen remotes.
- **App & deep-link launching**: Launch built-in aliases (`app:youtube`, `app:netflix`, `app:prime`, `app:disney`, `app:plex`, `app:spotify`, `app:appletv`, `app:music`, `app:infuse`, `app:hulu`, `app:max`), any bundle ID (`app:com.example.app`), or URL (`https://...`).

## Pair in Harmony-NG Setup

1. Wake the Apple TV. Connect it and the Hub to the same local network.
2. In Setup, choose **Apple TV** under devices and install the plugin if prompted.
3. Enter its IP address from **Settings > Network** or its local hostname. Setup discovers the Companion port automatically. If you know the port and discovery is unavailable, enter it under **More settings**.
4. Select **Pair with Apple TV** and type all four digits shown on the television, including any leading zero. Save the device once pairing succeeds.
5. Test **Home**. If you changed the address or port during pairing, start pairing again for that Apple TV.

The Hub stores pairing credentials separately from the device settings. A different plugin with the same `apple-tv` id may use an incompatible pairing format. This update does not migrate private Companion credentials.

## Pair in the Hub web interface
1. Ensure your Apple TV is awake and on the same local network as the Harmony-NG Hub (for automatic mDNS port discovery).
2. Add an **Apple TV** device (or use the **Apple TV** template) and enter its **Hostname / IP Address**. Leave **Companion Port** at `0` for mDNS auto-discovery.
3. Click **Pair with Apple TV** in the Hub UI and enter the **4-digit PIN** displayed on the Apple TV screen.

## Configuration Fields
| Field | Type | Required | Description |
|---|---|---|---|
| `host` | String | **Yes** | IP address or hostname of the Apple TV (e.g., `192.168.1.50`). |
| `port` | Number | No | Companion TCP port (`0` = auto-discover via mDNS). |
| `mac` | String | No | MAC address for Wake-on-LAN fallback (learned automatically while online). |

## Supported Commands (`PLUGIN:apple-tv:<command>`)
- **Navigation**: `Up` (`DirectionUp`), `Down` (`DirectionDown`), `Left` (`DirectionLeft`), `Right` (`DirectionRight`), `Select` (`OK`, `Enter`), `Menu` (`Back`, `Return`, `Exit`), `Home` (`TopMenu`, `TV`), `Guide`, `Siri` (`Voice`, `Search`), `Screensaver`.
- **Media & Volume**: `PlayPause`, `Play`, `Pause` (`Stop`), `SkipForward`, `SkipBackward` (`SkipBack`), `NextTrack`, `PreviousTrack`, `AppSwitcher`, `VolumeUp`, `VolumeDown`, `ChannelUp`, `ChannelDown`, `FastForward` (`SkipForward`, `Fwd`), `Rewind` (`SkipBackward`, `Rev`), `Next` (`NextTrack`), `Previous` (`PreviousTrack`, `Prev`), `Mute`, `ControlCenter`.
- **Power & Session**: `PowerOn`, `PowerOff`, `PowerToggle`, `WakeOnLan`, `Connect`, `Disconnect`.
- **Apps & URLs**: `app:<alias>`, `app:<bundle_id>`, `launch:<bundle_id>`, `https://...`, `http://...`.

## Limitations
- Targets **Companion Link** (tvOS 13+); legacy Apple TV 2/3 (DMAP) is not supported.
- Arbitrary keyboard text entry requires MRP-over-AirPlay-2 tunneling and is not included.

## Attribution
This plugin is based on the protocol documentation and reverse-engineering work of the open-source [**pyatv**](https://pyatv.dev/documentation/) project:
- **[pyatv Documentation](https://pyatv.dev/documentation/)** ([postlund/pyatv](https://github.com/postlund/pyatv), MIT License): Companion Link protocol framing, Pair-Setup / Pair-Verify cryptographic flow, OPACK binary serialization, `_hidC` button codes, `_launchApp`, and `FetchAttentionState` specifications.

This is an independent C implementation written from the documented protocol specifications. No upstream code from `pyatv` is copied.
