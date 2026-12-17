# PS5 AVA1 (`ps5-ava`)

Control a jailbroken PlayStation 5 running [`ps5upload`](https://github.com/phantomptr/ps5upload) over the [AVA1](https://github.com/phantomptr/ava1) encrypted binary RPC protocol (TCP port `9120`).

## Features

- **Encrypted Transport:** `Noise_XX_25519_ChaChaPoly_BLAKE2b` with persistent Curve25519 client identity and verified PS5 peer key pinning (using bundled Monocypher).
- **6-Digit CPace Pairing:** Pairs directly with `ps5upload` using the 6-digit pairing notification shown on the PS5 screen.
- **Direct Game/App Launching:** Launch installed titles by `PPSAxxxxx` / `CUSAxxxxx` ID (`launch:PPSA01234`, `app:PPSA01234`, or `PPSA01234`).
- **App Lifecycle & Power:** Kill, suspend, or resume the foreground app (`KillCurrent`, `kill:PPSA01234`, `SuspendCurrent`, `ResumeCurrent`), open the PS5 Web Browser (`Browser`), send on-screen PS5 toast notifications (`toast:Hello`), and trigger `Standby` (Rest Mode), `PowerOff` (Shutdown), or `Reboot`.

## Prerequisites

1. Install [`ps5upload`](https://github.com/phantomptr/ps5upload) (`ps5upload.elf`) on your jailbroken PS5.
2. **Auto-load `ps5upload.elf`:** Configure your jailbreak auto-loader (e.g. WebKit Auto-loader, Y2JB, or Payload Manager `autoload.txt`) to auto-load `ps5upload.elf` after exploitation. That way TCP port `9120` comes up automatically whenever the PS5 is liberated.

## Pairing

1. Ensure `ps5upload.elf` is running on your PS5 (if another device is already paired, open the pairing window on `ps5upload` first; otherwise `ps5upload` opens its pairing window automatically for 5 minutes after startup when no peers are paired).
2. In Harmony-NG, enter the PS5 IP address and press **Pair with PS5**.
3. Enter the 6-digit code shown on the PS5 notification.

## Commands

| Command (`PLUGIN:ps5-ava:...`) | Action |
|---|---|
| `PowerOff` / `Shutdown` | Power off PS5 (`power.control` `shutdown`) |
| `Standby` / `Rest` | Enter Rest Mode (`power.control` `standby`) |
| `Reboot` | Reboot PS5 (`power.control` `reboot`) |
| `Connect` / `Disconnect` | Open / close the AVA1 control session |
| `launch:<title_id>` | Launch title (`app.launch`, e.g. `launch:PPSA01234`) |
| `app:<title_id>` | Alias for `launch:...` |
| `PPSAxxxxx` / `CUSAxxxxx` | Direct title ID shorthand |
| `KillCurrent` | Kill foreground running app (`proc.focus` + `app.lifecycle`) |
| `kill:<app_id_or_title>` | Kill specific running app |
| `SuspendCurrent` / `ResumeCurrent` | Suspend / resume foreground app |
| `Browser` | Launch PS5 Web Browser (`app.launch_browser`) |
| `toast:<message>` | Display PS5 system toast notification (`toast.send`) |
| `Status` | Query `node.info` and log payload version/platform |
| `PayloadShutdown` | Stop `ps5upload.elf` (`node.shutdown`) |

## Pairing with `ps5-wake` / `ps5-remote`

TCP `:9120` is only reachable while the PS5 is awake and `ps5upload.elf` is running. Use `ps5-wake` (Bluetooth) or `ps5-remote` (Remote Play) to wake the console from Rest Mode / power-off.

## Optional Popular PS5 Game Commands (`optional_commands`)

Common US/global `PPSA` title IDs included in `manifest.json`'s `optional_commands` (add any as `PLUGIN:ps5-ava:launch:<PPSAxxxxx>`):

- **Astro Bot:** `PLUGIN:ps5-ava:launch:PPSA21564`
- **Black Myth: Wukong:** `PLUGIN:ps5-ava:launch:PPSA23226`
- **Cyberpunk 2077:** `PLUGIN:ps5-ava:launch:PPSA03974`
- **Elden Ring / Shadow of the Erdtree:** `PLUGIN:ps5-ava:launch:PPSA04609`
- **Final Fantasy VII Rebirth:** `PLUGIN:ps5-ava:launch:PPSA08666`
- **Fortnite:** `PLUGIN:ps5-ava:launch:PPSA01922`
- **Ghost of Tsushima Director's Cut:** `PLUGIN:ps5-ava:launch:PPSA02225`
- **Ghost of Yotei:** `PLUGIN:ps5-ava:launch:PPSA26344`
- **God of War Ragnarok:** `PLUGIN:ps5-ava:launch:PPSA08329`
- **Gran Turismo 7:** `PLUGIN:ps5-ava:launch:PPSA01317`
- **Grand Theft Auto V:** `PLUGIN:ps5-ava:launch:PPSA01720`
- **Helldivers 2:** `PLUGIN:ps5-ava:launch:PPSA01413`
- **Horizon Forbidden West:** `PLUGIN:ps5-ava:launch:PPSA01521`
- **Marvel's Spider-Man 2:** `PLUGIN:ps5-ava:launch:PPSA03016`
- **Minecraft:** `PLUGIN:ps5-ava:launch:PPSA17221`
- **Monster Hunter Wilds:** `PLUGIN:ps5-ava:launch:PPSA07862`
- **Returnal:** `PLUGIN:ps5-ava:launch:PPSA01284`
- **Stellar Blade:** `PLUGIN:ps5-ava:launch:PPSA13196`

See `manifest.json` for the full 45-title `optional_commands` list.
