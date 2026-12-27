# PlayStation 5 Remote Play Plugin (`ps5-remote`)

Control a PlayStation 5 console over the local network using Sony's Remote Play protocol, wake from Rest Mode / put into Rest Mode, type on-screen keyboard text, and run a configurable Remote Play navigation macro (`Liberate`).

> **Note:** Sony's Remote Play protocol exposes navigation (`GoHome` and DualSense controller inputs) not a direct PPSA title-ID launch RPC. Re-liberation is therefore implemented as a configurable Remote Play button macro paired with an optional TCP port check (`probe_port`, default `9021`). Cold wake from full power-off over Bluetooth remains in [`ps5-wake`](../ps5-wake); both plugins are combined in [`devices/ps5.json`](../devices/ps5.json).

## Protocol Attribution

`ps5-remote` is an independent clean-room C implementation built on [`common/plugin.h`](../common/plugin.h) and BearSSL (`libbearssl.so.0`). No upstream code was copied. Protocol design and wire constants are attributed to:

- **reactor** — <https://gitlab.com/psreactor/core> (AGPL-3.0-only), checked during design for PS5 Remote Play key formats, wake/rest behavior, and macro workflow patterns.
- **chiaki / chiaki-ng** — <https://github.com/streetpea/chiaki-ng> (originally <https://git.sr.ht/~thestr4ng3r/chiaki>, AGPL-3.0 with OpenSSL exception) for reverse-engineering and documenting Sony's Remote Play discovery (`9302`), registration (`9295`), RPCrypt, ctrl channel (`0x14` / `0x50` / `0x23`), Takion UDP (`9296`), GKCrypt/GMAC, and DualSense v12 feedback/history encoding.

## Prerequisites on the PS5

1. Enable **Settings > System > Remote Play > Enable Remote Play**.
2. To allow `PowerOn` from Rest Mode, enable **Settings > System > Power Saving > Features Available in Rest Mode > Stay Connected to the Internet** and **Enable Turning On PS5 from Network**.
3. Find your **PSN Account ID** (8-byte value as 12-char base64, `0x`-hex, or decimal). Note: for offline-activated accounts, use the Account ID stored on the active local profile.

## Pairing & Credentials

You can pair in any of three ways:

1. **One-step `link_pin` in device settings:** Enter `host`, `account_id`, and the 8-digit `link_pin` from **Settings > System > Remote Play > Link Device**, save the device, and tap `Connect` (or any command). Once paired, `cred-<host>.json` (`0600`) is saved under `HARMONY_PLUGIN_DATA` and any stale `link_pin` left in config is ignored.
2. **Hub `pin_display` pairing (`pin_length: 8`):** Save `host` and `account_id` first and tap `Connect` once so the Hub caches `acct-<host>.txt`, then click **Pair with PS5** and enter the 8-digit PIN (or pass `<AccountID>:<8-digit PIN>` via `/api/plugins/pair`).
3. **Manual credentials:** Enter `regist_key` (1–16 printable ASCII chars) and `morning` (`rp_key`, 32 lowercase hex chars) directly in device settings.
4. If your PS5 user profile has a 4-digit passcode, set `login_pin`.

### Pairing on a Jailbroken PS5 (OnionHEN & `ps5upload`)

On a jailbroken PS5 (especially with an offline-activated profile), you can use **OnionHEN** and **`ps5upload`** to enable Remote Play, obtain your Account ID, and generate the pairing PIN:

- **OnionHEN:**
  1. Ensure your user profile is activated. If not, open **OnionHEN Toolbox > Account > Account activation** and activate the profile first.
  2. Open **OnionHEN Toolbox > Network > Remote Play** (or **Settings > System > Remote Play**), enable Remote Play, and generate an 8-digit pairing PIN.
  3. Note the profile's **Account ID** (base64, `0x`-hex, or decimal) and enter it as `account_id` in Harmony-NG along with the 8-digit `link_pin` (or use **Pair with PS5**).
- **`ps5upload`:**
  1. Make sure `ps5upload.elf` is running on the PS5.
  2. You can use `ps5upload`'s Remote Play setup (`Play > Set up`) to retrieve your console's local Account ID or configure Remote Play on offline profiles, then pair in Harmony-NG using the 8-digit PIN from **Settings > System > Remote Play > Link Device**.

## Liberation Setup (`Liberate`) & `ps5-lockshellui`

The `Liberate` command runs a Remote Play button macro designed to launch your Jailbreak auto-loader from the **first slot of the Media tab**. Because PS5 ShellUI normally reorders Media tiles by most recent use, you should install and **auto-load** the [`ps5-lockshellui`](https://github.com/fluffy-godzilla/ps5-lockshellui) payload so your Jailbreak loader stays pinned in that slot.

Place your configuration at `/data/lockshellui/config.ini` on the PS5. Below is an example configuration with **WebKit Auto-loader** (`WKAL00001`) currently pinned as the first Media tab icon, and **Y2JB** (`PPSA01650`) included as an alternative (uncomment `PPSA01650` and comment `WKAL00001` if you use Y2JB):

```ini
# Lock ShellUI configuration

[general]
debug=0
# set to 1 to probe, apply and exit
oneshot=0
# set to 1 to disable popup notifications
quiet=0

# Icon visibility, same for each user
[visibility]
# Playstation Plus
NPXS40037=0
# Playstation Store
NPXS40047=0
# All Apps
NPXS40056=0
# Media Gallery
NPXS40075=0
# Welcome
NPXS40063=0
# Game Library
NPXS40071=1
# App Library
NPXS40139=1

# This allows to 'pin' app icons to their specific spot in the corresponding
# tab. The smaller the number, the more to the left it is on screen in the tab.
# The second icon in the tab is usually the default one when you switch to that
# tab, so Welcome for games, and Y2JB for Media, in this example.
# All icons that aren't specified here will use their builtin sort values and
# will be sorted by PS5 ShellUI based on their last access time.
[sort]
# Game Library is the first fixed icon in the Games tab
#NPXS40071=10
# Welcome is the second fixed icon in the Games tab
#NPXS40063=12
# WebKit AutoLoader is the first fixed icon in the Media tab
WKAL00001=20
# Youtube/Y2JB is the second fixed icon in the Media tab
#PPSA01650=21
```

## Liberation Sequences (`Liberate` / `LiberateMedia2`) & `PortCheck`

`Liberate` (1st item on the Media tab) and `LiberateMedia2` (2nd item on the Media tab) are native Harmony-NG device sequences (`optional_commands` in `manifest.json`) that start with `PortCheck` (`stopOnError: true`) followed by `Connect` (`stopOnError: true`) and a short settle delay before `Home`.

When `probe_port` is non-zero (default `9021`), `PortCheck` tests TCP connect first and replies with an error if the port already accepts connections, stopping the sequence early. Set `probe_port` to `0` to always run the sequence.

`Connect` replies once the Remote Play session is established (or immediately if already connected). The Hub waits up to 2 seconds for that reply: a handshake that fails within that time stops the sequence, while a slower handshake lets the sequence go on. Commands received while the handshake is still running are queued in FIFO order with their inter-command timing preserved, sent once the session is up, and dropped if the handshake fails. A button held during that time is pressed after the queued commands.

> **Upgrading from `<= 1.0.4`:** `liberation_macro` has been removed from plugin config. `PortCheck` is now a default command; add `Liberate` (or `LiberateMedia2`) from **Optional Commands** in the device editor (and `PortCheck` too if updating an existing device), and update any remote button mapped to the old `Liberate` plugin command to use the new sequence command.

## Supported Commands

- **Power & Session:** `PowerOn`, `PowerOff` (`goto_bed` Rest Mode), `PowerToggle`, `Connect`, `Disconnect`
- **Liberation:** `PortCheck` (default command), `Liberate` (optional sequence, Media slot 1), `LiberateMedia2` (optional sequence, Media slot 2)
- **Navigation & DualSense (supports `press` / `repeat` / `release` holds):** `GoHome` (`Home`), `Cross` (`Select`), `Circle` (`Back`), `Square`, `Triangle`, `Up`, `Down`, `Left`, `Right`, `L1`, `R1`, `L2`, `R2`, `L3`, `R3`, `Options` (`Menu`), `Share` (`Create`), `Touchpad`, `PS`
- **On-Screen Keyboard:** `text:<string>` (replaces OSK text and accepts)
