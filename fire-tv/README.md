# Fire TV · experimental

Controls Fire TV sticks, cubes and Fire TV Edition sets (Insignia, Toshiba, ...) over the local
service of Amazon's Fire TV remote app. No ADB, developer mode or Bluetooth pairing is needed.
The service is not documented by Amazon, and the plugin has not been tested on real hardware yet.

## Set up

1. Add **Amazon Fire TV** from the device templates (**Insignia Fire TV** for an Insignia set),
   or the plugin's own device. The Hub must reach TCP ports 8009 and 8080 of the Fire TV.
   Reserve its address in the router, or use its host name.
2. Choose **Pair with Fire TV** and enter the 4-digit PIN from the screen within two minutes.
3. Test Home, the arrows and Back.

Pair again when the address changes, after a factory reset, or when the Fire TV stops accepting
the pairing.

## Moving from `insignia-fire-tv`

`fire-tv` replaces `insignia-fire-tv` (0.1.1). To move an existing Hub setup:

1. Install **Amazon Fire TV Remote** (`fire-tv`) from the Marketplace.
2. Point the existing Insignia Fire TV device at `fire-tv` (update its plugin commands from
   `PLUGIN:insignia-fire-tv:...` to `PLUGIN:fire-tv:...`, or add a new device from the **Insignia
   Fire TV** template).
3. Run **Pair with Fire TV** and enter the 4-digit PIN shown on screen.
4. Remove the old `insignia-fire-tv` plugin.

## Commands

| Commands | Notes |
| :--- | :--- |
| `DirectionUp` `DirectionDown` `DirectionLeft` `DirectionRight` | Also `Up`, `Down`, `Left`, `Right`. A held button repeats. |
| `Select` `Back` `Home` `Menu` | `Select` also as `OK`, `Enter`. |
| `PlayPause` | `Play` and `Pause` send the same toggle: the service has no separate ones. |
| `SkipForward` `SkipBack` | Seeks 10 seconds. Also `FastForward`, `Rewind`. |
| `PowerOn` (`Wake`) | Wakes the device over port 8009, else with Wake-on-LAN. |
| `PowerOff` (`Sleep`) | A device that already sleeps is not woken. |
| `PowerToggle` | Sleep when it answers, else `PowerOn`. |
| `WakeOnLan` | The MAC address is learned while the device is on. |
| `Netflix` `YouTube` `PrimeVideo` `DisneyPlus` `Plex` `Kodi` `Spotify` `Twitch` `Hulu` `Max` | The app must be installed. |
| `app:<name or package>` | For example `app:com.netflix.ninja`. |
| `text:<text>` | Types into the selected text field. |

The service has no commands for volume, mute, stop, inputs or next and previous track. Use
infrared, or the [`android-adb`](../android-adb/) plugin for the keys.

## Behavior

- Only a pairing that shows its PIN accepts a new TLS key. The key's fingerprint and the token are
  stored together, per address, in the plugin's private data directory. Pair on a trusted network.
- A command is never sent twice. When the device does not take a connection, it is woken and the
  connection is tried again for 5 seconds.
- A TV in deep standby may answer only Wake-on-LAN or infrared.

Protocol references: [hms-firetv](https://github.com/hms-homelab/hms-firetv) and
[FireTVRest](https://github.com/SLC-Josh/FireTVRest).
