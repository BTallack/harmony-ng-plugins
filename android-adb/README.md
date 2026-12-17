# Android ADB Remote Plugin for Harmony-NG

Native C daemon for controlling any Android-based device (Android TV, Google TV, Amazon Fire TV, Nvidia Shield, tablets) over **ADB over TCP** (port `5555`).

## Highlights

- **Universal Android Compatibility**: Works on any device with **Developer Options > ADB Debugging / Network Debugging** enabled.
- **Accept-on-TV RSA Pairing**: Generates a 2048-bit RSA keypair once using the Hub's shared `libbearssl.so.0` and stores it in `/data/harmony/plugin-data/android-adb/adbkey`.
- **Full Remote & Shell Control**: Navigation/media keys (including `--longpress` holds), text input, app launching (`monkey` / `am start`), arbitrary `shell:<cmd>`, `Reboot`, and Wake-on-LAN fallback.

## Supported Commands

- **Navigation**: `Home`, `Back`, `Select` (`Enter`, `OK`), `Up` (`DirectionUp`), `Down` (`DirectionDown`), `Left` (`DirectionLeft`), `Right` (`DirectionRight`), `Menu`, `0`–`9`
- **Media**: `Play`, `Pause`, `PlayPause`, `Stop`, `Rewind`, `FastForward`, `Next`, `Previous`
- **Volume & Power**: `VolumeUp`, `VolumeDown`, `Mute`, `PowerOn`, `PowerOff` (`Sleep`), `PowerToggle`, `WakeOnLan`, `Reboot`
- **Text Input**: `text:<string>`
- **App Launching**: `app:<package_name_or_uri>` / `launch:<package_name_or_uri>`
- **Shell Commands**: `shell:<command>` (e.g. `shell:am force-stop com.netflix.ninja`)
- **Connection**: `Connect`, `Disconnect`
