# Amazon Fire TV Remote Plugin for Harmony-NG

Native C daemon for local network control of Amazon Fire TV OS devices via the **WhisperPlay / Lightning HTTPS REST API** (port `8080`) and **DIAL** wake/launch (port `8009`) — no ADB debugging required.

## Highlights

- **Zero ADB Dependency**: Uses the official Fire TV Remote app protocol over HTTPS (`8080`) + DIAL (`8009`).
- **4-Digit PIN Pairing**: Displays a 4-digit PIN on the Fire TV screen and stores the issued `X-Client-Token` in `/data/harmony/plugin-data/fire-tv/state.txt`.
- **Shared BearSSL**: Links against the Hub's `/data/harmony/lib/libbearssl.so.0` (`requires_libs`).
- **Wake-on-LAN Fallback**: Automatically learns the device's MAC address while awake and falls back to Wake-on-LAN on `PowerOn` when the device is unreachable.

## Supported Commands

- **Navigation**: `Home`, `Back`, `Select` (`Enter`, `OK`), `Up` (`DirectionUp`), `Down` (`DirectionDown`), `Left` (`DirectionLeft`), `Right` (`DirectionRight`), `Menu`
- **Media**: `Play`, `Pause`, `PlayPause`, `Stop`, `Rewind`, `FastForward`, `Next`, `Previous`
- **Volume & Power**: `VolumeUp`, `VolumeDown`, `Mute`, `PowerOn`, `PowerOff` (`Sleep`), `PowerToggle`, `WakeOnLan`
- **Text Input**: `text:<string>`
- **App Launching**: `app:<shortcut_or_package>` (`netflix`, `prime`, `youtube`, `disney`, `plex`, `kodi`, `spotify`, `twitch`, `hulu`, `max`, or any package name)
- **Channel Digits**: `channel:<digits>`
- **Connection**: `Connect`, `Disconnect`
