# Device templates

Ready-made devices for Harmony-NG. The Hub's web UI lists `devices/index.json` under
**Create New Appliance / Device > From template**. The user picks a template, ticks the
transports to use, installs the plugin if one is needed, and fills in the setup fields. The UI
then saves one combined device (harmony-ng `docs/API.md` 3.10).

`scripts/device_templates.py . --write` checks every template and writes `index.json`. CI runs it
without `--write` (from `scripts/run_host_tests.sh`) and fails when a template would be cut or
refused by the Hub, or when the index is out of date.

A template holds values only. When a model needs something the format cannot express (a device
field the Hub does not have yet), the Hub gets a generic field first, in a harmony-ng pull request
agreed in an issue, and the template uses it afterwards: see
[Where a change belongs](https://github.com/Harmony-NG/harmony-ng/blob/main/docs/PLUGINS.md#where-a-change-belongs-core-template-or-plugin). `bt.settings` below came that way (harmony-ng#893, harmony-ng#932).

## Format (`devices/<id>.json`, schema 1)

```json
{
  "schema": 1,
  "id": "denon-avr",
  "name": "Denon / Marantz AV receiver",
  "manufacturer": "Denon",
  "model": "AVR-X / SR / NR (2016 and later)",
  "category": "receiver",
  "icon": "receiver",
  "description": "One line for the template list.",
  "transports": {
    "tcp":  { "label": "Telnet (port 23)", "default": true,
              "connection": { "netHost": "{{host}}", "netPort": 23 } },
    "http": { "label": "HTTP (port 8080)",
              "connection": { "netHost": "{{host}}", "netPort": 8080 } },
    "plugin": { "label": "...", "id": "sony-bravia", "config": { "host": "{{host}}" },
                "default_commands": true },
    "ir":   { "label": "Infrared (learn the codes later)" }
  },
  "setup": {
    "message": "Shown above the fields: what to set on the device first.",
    "fields": [ { "key": "host", "label": "IP address", "type": "string", "required": true } ]
  },
  "commands": [
    { "name": "PowerOn", "transport": "tcp", "tcpPayload": "PWON\\r" },
    { "name": "PowerOn", "transport": "http", "httpPath": "/goform/formiPhoneAppDirect.xml?PWON" }
  ]
}
```

- `transports` uses the keys `ir`, `bt`, `http`, `tcp`, `mqtt` and `plugin`. **Their order is the
  priority**: when two ticked transports have a command of the same name, the first transport's
  command is kept. Transports with `"default": true` start ticked, and at least one must have it.
- `connection` (http, tcp) holds the fields of an HTTP or TCP device: `netHost`, `netPort`,
  `netTls`, `netTlsVerify`, `netTimeoutMs`, `httpHeaders`, `httpAuthType`, `httpUser`,
  `httpPassword`, `httpToken`.
- `plugin.id` must be in `repository.json`. The UI offers to install it. `config` becomes the
  device's plugin settings, and `"default_commands": true` adds the plugin's own commands.
- `bt.settings` (optional, `bt` transport only) gives the Bluetooth host identity the Hub advertises
  to the device when it connects as a keyboard (harmony-ng `docs/API.md` 3.2, device fields
  `btVendorId`, `btProductId` and `btName`). Its keys are `vendor_id` and `product_id` (0 to 65535,
  a number or a `0x000D` hex string) and `name` (1 to 63 printable characters); no other key is
  accepted. Without it the Hub uses its defaults (`0x046D`, `0xC52B`, `Harmony Keyboard`). The host
  usually keeps what it read while pairing: pair it again after changing the identity. A value may
  be a whole `{{key}}` placeholder for a setup field, like the other template strings. The block is
  read only by Hub releases after v4.0.1 (harmony-ng#932); v4.0.1 and older ignore
  `bt.settings`. Example: `"bt": { "label": "Bluetooth (Hisense identity)",
  "default": true, "settings": { "vendor_id": "0x000D", "product_id": "0x3838", "name": "Hisense" }
  }`.
- `setup.fields` have the types `string`, `password` and `number`, plus optional `default`,
  `placeholder` and `required`.
- `{{key}}` in any string is replaced with the field's value. A string that is only `{{key}}`
  takes the value as typed, so `"netPort": "{{port}}"` with a number field gives a number. Note
  that `{device}` and `{command}` (single braces) are left for the Hub to fill in at send time.
- A command has the fields of its transport (harmony-ng `docs/API.md` 3.9):
  - http: `httpMethod`, `httpPath`, `httpBody` (at most 2048 bytes), `httpContentType`, and
    `httpHeaders` of its own (at most 8 together with the connection's);
  - tcp: `tcpPayload`, and `tcpFormat` `text` (escapes `\r \n \t \xHH`) or `hex`;
  - plugin: `keyCode` `PLUGIN:<id>:<command>`;
  - ir: `keyCode`, a Harmony code `G:<protocol>:(...)(<hex>)():<repeats>` with a protocol the
    Hub encodes (harmony-ng `payload/source/ir_encoder.c`), raw timings or Pronto hex.

  IR, BT and MQTT commands are usually added afterwards in the studio: learned, chosen from the
  key presets, or named for MQTT. A template ships IR codes only when they are known to work on
  the model (`samsung-tv.json`: the discrete HDMI codes, which win over the plugin's commands of
  the same name because `ir` comes first).
