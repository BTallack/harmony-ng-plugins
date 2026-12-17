# Insignia Fire TV · experimental

For Insignia Fire TV Edition sets that expose the local Fire TV remote service.
The Hub communicates over the LAN. No Bluetooth pairing or developer mode is needed.
Physical model compatibility remains unverified.

## Set up

1. Build for the Hub's platform with the repository build script. Install the matching
   plugin archive on a Hub with shared BearSSL support.
2. Add **Insignia Fire TV** from the device templates or the plugin device definition.
   Use a reserved IPv4 address. Turn on the TV and ensure the Hub can reach TCP 8009 and 8080.
3. Choose **Pair with TV**. Enter the four digits displayed on that TV within two minutes.
   Test Home, navigation and Back. Pair again if the TV changes its key or address.
4. Assign the directional keys, Select, Back, Home, Menu and PlayPause to your activity.
   SkipForward and SkipBack request ten-second seeks. Netflix and YouTube require
   the corresponding packages. App and playback support varies. Each press sends one command.
5. Test Sleep separately. For cold starts, enable the template's optional infrared transport,
   learn power from a compatible remote and allow the TV time to start before sending network keys.
   Keep toggle-only power manual unless the activity tracks power state. Volume and inputs
   also require separately configured codes or a receiver.

## Behavior and verification

DIAL requests start the remote service at pairing or if the command socket cannot connect.
Only the explicit pairing flow accepts a new TV key. The plugin stores the key fingerprint
and client token together per address in the Hub's private plugin data directory.
An interrupted command is never automatically replayed. Pair only on a trusted LAN.

The host test in scripts/run_host_tests.sh uses synthetic credentials, local TLS and
the plugin socket. On hardware, record the model and OS, confirm pairing and key actions,
restart the plugin to verify persistence, then test wake from standby with learned IR.
Report model-specific failures without sharing PINs, tokens or pairing files.

Protocol references: [FireTVRest](https://github.com/SLC-Josh/FireTVRest) and
[hms-firetv](https://github.com/hms-homelab/hms-firetv).
