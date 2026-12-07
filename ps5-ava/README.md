# PS5 AVA1 (`ps5-ava`)

Control a jailbroken PlayStation 5 running [`ps5upload`](https://github.com/phantomptr/ps5upload) over the [AVA1](https://github.com/phantomptr/ava1) encrypted binary RPC protocol (TCP port `9120`).

## Features

- **Encrypted Transport:** `Noise_XX_25519_ChaChaPoly_BLAKE2b` with persistent Curve25519 client identity and verified PS5 peer key pinning (using bundled Monocypher).
- **6-Digit CPace Pairing:** Pairs directly with `ps5upload` using the 6-digit pairing notification shown on the PS5 screen.
- **Direct Game/App Launching:** Launch installed titles by `PPSAxxxxx` / `CUSAxxxxx` ID (`launch:PPSA01234` or `PPSA01234`) or by title name (`launch:Astro`) resolved via `app.list` / `app.db_query`.
- **App Lifecycle & Power:** Kill, suspend, or resume the foreground app (`KillCurrent`, `kill:PPSA01234`, `SuspendCurrent`, `ResumeCurrent`), open the PS5 Web Browser (`Browser`), send on-screen PS5 toast notifications (`toast:Hello`), and trigger `Standby` (Rest Mode), `PowerOff` (Shutdown), or `Reboot`.

## Pairing

1. Start `ps5upload.elf` on your PS5 (if another device is already paired, open the pairing window on `ps5upload` first; otherwise `ps5upload` opens its pairing window automatically for 5 minutes after startup when no peers are paired).
2. In Harmony-NG, enter the PS5 IP address and press **Pair with PS5**.
3. Enter the 6-digit code shown on the PS5 notification.

## Commands

| Command (`PLUGIN:ps5-ava:...`) | Action |
|---|---|
| `PowerOff` / `Shutdown` | Power off PS5 (`power.control` `shutdown`) |
| `Standby` / `Rest` | Enter Rest Mode (`power.control` `standby`) |
| `Reboot` | Reboot PS5 (`power.control` `reboot`) |
| `Connect` / `Disconnect` | Open / close the AVA1 control session |
| `launch:<title_id_or_name>` | Launch title (`app.launch`, e.g. `launch:PPSA01234` or `launch:YouTube`) |
| `app:<title_id_or_name>` | Alias for `launch:...` |
| `PPSAxxxxx` / `CUSAxxxxx` | Direct title ID shorthand |
| `KillCurrent` | Kill foreground running app (`proc.focus` + `app.lifecycle`) |
| `kill:<app_id_or_title>` | Kill specific running app |
| `SuspendCurrent` / `ResumeCurrent` | Suspend / resume foreground app |
| `Browser` | Launch PS5 Web Browser (`app.launch_browser`) |
| `RefreshApps` | Refresh cached title list (`app.list` + `app.db_query`) |
| `toast:<message>` | Display PS5 system toast notification (`toast.send`) |
| `Status` | Query `node.info` and log payload version/platform |
| `PayloadShutdown` | Stop `ps5upload.elf` (`node.shutdown`) |

## Pairing with `ps5-wake` / `ps5-remote`

TCP `:9120` is only reachable while the PS5 is awake and `ps5upload.elf` is running. Use `ps5-wake` (Bluetooth) or `ps5-remote` (Remote Play) to wake the console from Rest Mode / power-off.
