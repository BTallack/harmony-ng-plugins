# PS3 Blu-ray remote (`ps3-bd-remote`)

Use a Sony PS3 Blu-ray remote (the PlayStation 3's Bluetooth remote) as a Harmony Hub input.

This is a data-only remote plugin: the archive holds `manifest.json` and nothing else. Its
`remote_definition` (transport `classic-hid-input-v1`) tells the Hub how to find and pair the
handset (`pairing`) and how to read its key reports. There is no program, so it runs on every Hub
platform (`"platform": "any"`).

After installing it from the marketplace, pair the handset under **Remotes** (or
`POST /api/bt-classic-input {"action":"pair"}`), holding START + ENTER until its light blinks. Its
keys then go through the remote key map like the Harmony remote's: `classic:<button>` binds a key
of this handset alone, and `classic:*` passes its keys through to a PS3 (see [`ps3`](../ps3/)).

It needs a Harmony-NG newer than 4.0.1.
A Linux box lists it too and has the same Bluetooth code, but nobody has tried it there yet.

## Button layout

`remote_definition.mapper.layout` holds the handset's button positions (`width`, `height`,
`hotspots`: pixel centres on the photo whose SHA-256 is `remote_definition.mapper.image`), so an
app can draw the button-mapping screen from the manifest the Hub reports. Keep every button in
`buttons` in `layout.hotspots`; `scripts/check_bd_plugins.py` runs from the host tests.
