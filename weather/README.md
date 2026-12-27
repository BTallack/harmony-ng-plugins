# Weather Plugin

The weather of a town, for the
[Weather app](https://github.com/Harmony-NG/harmony-ng-remote-plugins/tree/main/apps/weather) on the
touchscreen remotes: now, the next 6 hours and the next 5 days. It comes from
[Open-Meteo](https://open-meteo.com), without an account or a key.

A remote has no network of its own, so the Hub fetches the forecast. The plugin reports it as the
state of its device, and the app reads that state.

## Setup

1. Install this plugin (Harmony-NG 4.1.0 or newer).
2. Device Studio > Add Device > **Weather**. Enter the town, and set the device's state source to the
   plugin. The weather is there within about a minute.
3. Install the Weather app on the remote (**Remote plugins**).

The device has nothing to control, so it can be hidden on the remotes.

| Field | Default | What |
|---|---|---|
| `place` | | A town (`Paris, France`; in the US also `Springfield, IL`), a ZIP or postal code, or `latitude,longitude` |
| `label` | empty | The name the remote shows. Empty: the town's name |
| `celsius` | off | On: Celsius and km/h. Off: Fahrenheit and mph |

Up to 4 Weather devices are read. The app shows the first one whose name has "weather" in it.

When a town is not found, or it is the wrong one, use its ZIP code or its coordinates. The plugin's
log says when no town matches.

## Commands

| Command | Action |
|---|---|
| `Refresh` | Reports the weather again, and fetches it first when it is older than 5 minutes. The app sends it when it opens |

## What is sent, and where

- `api.open-meteo.com` gets the position every 15 minutes, rounded to two decimals (about 1 km).
- `geocoding-api.open-meteo.com` gets the town's name or ZIP code once, at the start and when the
  town changes. With coordinates nothing is sent there.
- Both go over HTTPS with the Hub's own client (`hub_fetch`), which checks the certificate.

Open-Meteo is free for non-commercial use, and its data is licensed under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/): weather data by
[Open-Meteo.com](https://open-meteo.com).

## State

`available` is true while there is weather less than 6 hours old. A fetch that fails is tried again
after 30 seconds, then after longer and longer waits, up to 16 minutes. `app`, `title`, `artist` and
`album` carry the text:

| Field | Example |
|---|---|
| `app` | `Home` |
| `title` | `64°F Partly Cloudy` |
| `artist` | `w1 29710000 -360 2 64 62\|10 2,65,11 2,67,12 3,69,20 51,70,40 63,68,70 195,66,80 0` |
| `album` | `8 58 10 F 404 1016\|2,71,52,10 95,71,58,80 63,66,51,0 3,62,44,20 0,64,41,0 2,68,47,10` |

- `artist`: format version, minutes since 1970, UTC offset in minutes, weather code, temperature,
  feels like, then the first hour and `code,temperature,chance of rain` for 6 hours. The last number
  counts the `Refresh` commands: the Hub sends an event only for a state that changed.
- `album`: wind, humidity, chance of rain, unit, sunrise and sunset in minutes of the day, then
  `code,high,low,chance of rain` for today and the next 5 days.
- A code is Open-Meteo's
  [weather code](https://open-meteo.com/en/docs#weather_variable_documentation), plus 100 at night.

## Tests

`run_tests.sh <work folder>` builds the plugin with the address and undefined behaviour sanitizers
and runs it against a fake Hub and a fake Open-Meteo (`test_fake_weather.py`): rounding, units, towns,
missing and damaged answers, retries, and devices that are added, changed and removed.
`scripts/run_host_tests.sh` runs it too.
