# Android ADB · experimental

Controls Android TV, Google TV, Fire TV, Nvidia Shield and other Android devices over ADB on TCP
(port 5555). The plugin has not been tested on real hardware yet.

## Set up

1. On the device, turn on **Developer options > USB / ADB / network debugging**. It must listen on
   a fixed TCP port. The "Wireless debugging" of Android 11 and later, with a pairing code, is
   another protocol and does not work.
2. Add the device with its address and choose **Pair via ADB**.
3. Choose **Always allow** on the device's screen within 45 seconds.

The Hub makes its 2048-bit RSA key once, at the plugin's first start. This can take a while.

## Commands

| Commands | Notes |
| :--- | :--- |
| `DirectionUp` `DirectionDown` `DirectionLeft` `DirectionRight` `VolumeUp` `VolumeDown` `Rewind` `FastForward` | A held button repeats. |
| `Select` `Back` `Home` `Menu` `Mute` `Play` `Pause` `PlayPause` `Stop` `Next` `Previous` `0` to `9` | Once per press. |
| `longpress:<key>` | A long press, for example `longpress:Home`. |
| `PowerOn` | Wakes the device over ADB, else with Wake-on-LAN. |
| `PowerOff` (`Sleep`) `PowerToggle` `Reboot` `WakeOnLan` | |
| `app:<package or URI>` (`launch:`) | For example `app:com.netflix.ninja`. |
| `text:<text>` | Types into the selected text field. Plain ASCII only, as Android's `input text`. |
| `shell:<command>` | For example `shell:am force-stop com.netflix.ninja`. |

## Behavior

- A command is sent once. It reports a failure when the device refuses it or when it ends with an
  error status.
- A command that still runs after 10 seconds is stopped, as the plugin handles one command at a time.
- The Allow question appears only when pairing, never on a button press.
- Anyone with ADB access controls the device fully. Use it on a trusted network.
