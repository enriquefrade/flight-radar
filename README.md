# Flight radar

Shows the last 3 aircraft that passed near a location on a Waveshare ESP32-S3-RLCD-4.2
(4.2" reflective LCD, 400 x 300). It also shows today's weather, the room temperature and
humidity from the board's sensor, and the battery level, and a small airplane wanders along
the top bar. The room temperature can read a few degrees high: the board warms the sensor.

The board runs on its own over Wi-Fi: it fetches flight positions from
[adsb.fi](https://adsb.fi), routes from [adsbdb](https://www.adsbdb.com), and the weather from
[Open-Meteo](https://open-meteo.com), with the place taken from its public IP address by
[ipapi.co](https://ipapi.co). All of these are free and need no key. adsb.fi data is for
personal, non-commercial use.

The same firmware also runs on your computer in an emulator, fed by a Python bridge that can
use adsb.fi, the Flightradar24 API (paid, needs a token) or simulated flights.

## On the board

- **Settings page:** http://flights.local/ (or the board's IP address): location, radius,
  how often to check, and colors (dark on light, or light on dark).
- **KEY button:** shows the settings address in the footer; press again for the weather.
- Routes are matched by callsign, so some can be wrong.

## Requirements

- [arduino-cli](https://arduino.github.io/arduino-cli/) with the ESP32 core 3.3.1
  (`arduino-cli core install esp32:esp32@3.3.1`) and the U8g2 and ArduinoJson libraries
  (`arduino-cli lib install U8g2 ArduinoJson`).
- The [esp-synth](https://github.com/enriquefrade/esp-synth) project checked out at `~/projects/esp-synth` (or set
  `ESP_SYNTH=`): it provides the display driver and the emulator.
- Python 3 (standard library only) for the bridge and the tests.

## Flash the board

```sh
cp wifi.example.json wifi.json   # then set your Wi-Fi name and password
make flash                        # builds, then writes the firmware and wifi.json
```

`wifi.json` is kept out of git. `make flash` copies it to a small file area on the board
(see `firmware/flights/partitions.csv`); the board reads it at start-up. To change networks,
edit the file and run `make flash` again. The board's USB serial port prints its status.

## Emulator

```sh
make test   # builds the emulator and runs the tests
make run    # board page on http://127.0.0.1:8090/, settings on port 8091
```

The bridge's settings page is open to your local network, with no login.

## Layout

| Path | What it is |
|---|---|
| `firmware/flights/flights.ino` | Display, serial commands, KEY button, battery, the airplane |
| `firmware/flights/net.cpp` | Board only: Wi-Fi, settings page, flights, routes, weather |
| `emulator/main.cpp` | Runs the sketch on the esp-synth emulator |
| `bridge/` | Python bridge for the emulator, with its pages |
| `tests/test_app.py` | Tests for the firmware (in the emulator) and the bridge |
