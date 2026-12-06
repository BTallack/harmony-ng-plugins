# PlayStation 5 Remote Play Plugin (`ps5-remote`)

Control a PlayStation 5 console over the local network using Sony's Remote Play protocol, wake from Rest Mode / put into Rest Mode, type on-screen keyboard text, and run a configurable Remote Play navigation macro (`Liberate` / `PowerOnAndLiberate`).

> **Note:** Sony's Remote Play protocol exposes navigation (`GoHome` and DualSense controller inputs) rather than a direct PPSA title-ID launch RPC. Re-liberation is therefore implemented as a configurable Remote Play button macro paired with an optional TCP port check (`probe_port`, default `9021`). Cold wake from full power-off over Bluetooth remains in [`ps5-wake`](../ps5-wake); both plugins are combined in [`devices/ps5.json`](../devices/ps5.json).

## Protocol Attribution

`ps5-remote` is an independent clean-room C implementation built on [`common/plugin.h`](../common/plugin.h) and BearSSL (`libbearssl.so.0`). No upstream code was copied. Protocol design and wire constants are attributed to:

- **reactor** — <https://gitlab.com/psreactor/core> (AGPL-3.0-only), checked at `/workspaces/projects/reactor` during design for PS5 Remote Play key formats, wake/rest behavior, and macro workflow patterns.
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

## Liberation Macro DSL (`liberation_macro`)

Comma-separated steps executed in order:

- `home[:wait_ms]` — sends ctrl `GoHome` (`0x14`), default wait `1000` ms.
- `wait[:ms]` — pauses `ms` without pressing buttons.
- `<button>[*repeat][:wait_ms]` — holds DualSense button for `150` ms, releases, waits `150` ms between repeats, then `wait_ms` (default `200` ms) after the step.

Default:

```text
home,up,right*3,cross:500,up*2,cross:500,right,cross*3:2000
```

When `probe_port` is non-zero (default `9021`), `Liberate` / `PowerOnAndLiberate` tests TCP connect first and skips the macro if the port already accepts connections. Set `probe_port` to `0` to always run the macro.

## Supported Commands

- **Power & Session:** `PowerOn`, `PowerOff` (`goto_bed` Rest Mode), `PowerToggle`, `Connect`, `Disconnect`
- **Liberation:** `Liberate`, `PowerOnAndLiberate`
- **Navigation & DualSense (supports `press` / `repeat` / `release` holds):** `GoHome` (`Home`), `Cross` (`Select`), `Circle` (`Back`), `Square`, `Triangle`, `Up`, `Down`, `Left`, `Right`, `L1`, `R1`, `L2`, `R2`, `L3`, `R3`, `Options` (`Menu`), `Share` (`Create`), `Touchpad`, `PS`
- **On-Screen Keyboard:** `text:<string>` (replaces OSK text and accepts)
