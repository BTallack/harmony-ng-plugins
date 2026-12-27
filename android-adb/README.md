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
| `Select` `Back` `Home` `Menu` `Mute` `Play` `PlayPause` `Stop` `Next` `Previous` | Once per press. Held on the virtual remote: a long press. |
| `Pause` `0` to `9` | Once per press, through `input keyevent`. |
| `longpress:<key>` | A long press, for example `longpress:Home`. |
| `PowerOn` | Wakes the device over ADB, else with Wake-on-LAN. |
| `PowerOff` (`Sleep`) `PowerToggle` `Reboot` `WakeOnLan` | |
| `app:<package or URI>` (`launch:`) | For example `app:com.netflix.ninja`. |
| `text:<text>` | Types into the selected text field. Plain ASCII only, as Android's `input text`. |
| `shell:<command>` | For example `shell:am force-stop com.netflix.ninja`. |

## Virtual remote

On a device with Android's `hid` tool (Android 7 and later), the plugin registers a virtual remote
control on the first key after it connects. The keys in the first two rows of the table then
arrive in about 20 ms, as on a real remote. With `input keyevent` each key takes about 0.3 s, and
quick presses fall behind.

- Registering takes 0.3 to 0.9 s, once per connection. The device may reset its input once.
- A held button goes down on the device and repeats there until the release. If neither a repeat
  nor the release comes within 0.6 s, the plugin releases the key.
- If the network drops while a button is held, the key repeats until the device notices that the
  connection is gone.
- A key from the virtual remote may wake a sleeping device, which `input keyevent` does not.
- A device without the tool, or where it fails (some Fire OS and vendor builds), gets
  `input keyevent`. The plugin tries the virtual remote again after 10 minutes.
- `longpress:`, `text:`, `Pause`, the digits and the power keys always use `input`. A remote's
  Pause button reaches Android as BREAK, not as media pause.
- Each registration gets a name of its own (`Harmony-NG Remote` and four hex digits), so a remote
  that an earlier connection left on the device is not taken for the new one.
- The remote uses USB ID `1209:0001`, the [pid.codes](https://pid.codes) test ID. Android has no
  key layout file for it, so its generic layout maps the keys. It is not a product ID of its own.

## Behavior

- A command is sent once. It reports a failure when the device refuses it or when it ends with an
  error status.
- A command that still runs after 10 seconds is stopped, as the plugin handles one command at a time.
- The Allow question appears only when pairing, never on a button press.
- Anyone with ADB access controls the device fully. Use it on a trusted network.
