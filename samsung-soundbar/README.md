# Samsung Soundbar

Controls a Samsung soundbar on the local network, without the SmartThings cloud: power, volume,
mute, inputs and sound modes. Tested on a HW-Q900T (firmware 1022.0); other Tizen "NetworkAudio"
bars expose the same resources.

The bar speaks OCF: CoAP over DTLS 1.2 with a pre-shared key (ECDHE-PSK, AES-128-CBC,
SHA-256). `ocf_dtls.h` is a client for that one cipher suite, ported from
[smartthings-local](https://pypi.org/project/smartthings-local/) 0.1.27, on the Hub's shared
`libbearssl.so.0`. The plugin keeps one session open and reopens it when the bar has dropped it.

## Setup

| Field | Value |
|---|---|
| Hostname / IP Address | the bar's address (give it a fixed lease), or its name: looked up again when the bar stops answering |
| Secure CoAP Port | the `port` of the `"sec": true` links in the bar's `/oic/res` (51879 on the HW-Q900T). It changes when the bar restarts: when the bar does not answer here, the plugin asks it for the new one (plain CoAP, UDP 5683) and uses that; this field can keep the old one. |
| OCF Identity | the bar's credential identity, a UUID |
| Pre-Shared Key | its key, 32 or 64 hex digits |

The identity and key are the ones the LocalThings Home Assistant integration uses for the bar.
The plugin never logs them.

The plugin talks to each bar from a fixed UDP port, 60000 plus the last number of the bar's
IPv4 address: the bar keeps a table entry per client address and port with no time limit, so
a new port per connection would fill it.

## Commands

`PowerOn`, `PowerOff`, `PowerToggle`, `VolumeUp`, `VolumeDown` (one step per press or repeat),
`Volume` (0-100), `Mute` (toggle), `MuteOn`, `MuteOff`, `InputHDMI1`, `InputHDMI2`,
`InputOptical`, `InputBluetooth`, `InputWiFi`, `SoundStandard`, `SoundSurround`, `SoundGame`,
`SoundAdaptive`.

The bar takes 150-400 ms to answer any request, so `VolumeUp` and `VolumeDown` save requests: a
single press is one relative step (`/sec/networkaudio/volumeUpDown`, body `volumeUp` or
`volumeDown`, never sent twice: the bar would step again), and while a key is held, the repeats
that arrived during the last request are sent as one absolute write. Every repeat still counts
as one step. Like the bar's own remote, a volume change unmutes.

An input command turns the bar on. Right after power on the bar answers an input command without
switching. The plugin checks the input after 1 s, sends it again until the bar shows it, for at
most 15 s, and checks once more 2 s later. `PowerOff` or another input command replaces it.

## State

The plugin reads power, input, volume and mute 1.5 s after the last command (5 s after a volume
key) and every 25 s, and reports them to the Hub. The Hub uses the reports once the device's
`stateSource` is `plugin` (`POST /api/device-save`). The plugin reads the Hub's device list when it
starts and every minute, so the state of such a device is known without a command first. It reads
the bar only between keys, one request at a time.

- Inputs are reported by the names of the device's input list: the entry whose command selects the
  input (`InputHDMI1`), or one without a command whose own name matches (`HDMI 1`). An input the
  list does not have is reported as null. Without a list they are `HDMI1`, `HDMI2`, `Optical`,
  `Bluetooth` and `WiFi`.
- The bar takes over a second for an answer now and then: a read without one is made again on the same
  session, and then on a new one. A bar that still does not answer is tried once more after 2 s and then
  reported unavailable; from then on it is tried every 30 s.
- Up to four soundbars.

## Replies

Every command gets a reply (`stopOnError` in a sequence): ok once the bar has taken it, else the
reason. A bar that does not answer is given up after 1.8 s, because the Hub waits 2 s. For an input
command, ok means the bar took it; it may switch a moment later (see above).

## Development

- `test_fake_soundbar.py` runs the plugin against `fake_soundbar.c`, the bar's side of the
  handshake and its resources (`scripts/run_host_tests.sh`). `test_resolve.h` stands in for the name server there.
- `tools/sb_probe.c` talks to a real bar from a Mac or PC: it only reads unless given `--write`.
  `tools/test_encoding.py` checks its requests byte for byte against smartthings-local.
