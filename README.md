# Local weather

The latest readings from the Bureau of Meteorology's weather stations nearest you, on an M5Stack CoreS3: the nearest station in full, the others around you, and trends that build up while it runs.

![Now, Nearby, Trend and Info screens](docs/screens.png)

## What it does

- **Now** shows the nearest station with a thermometer and a recent reading, or the one you picked: temperature, feels like, today's maximum and minimum, wind and gusts with an arrow showing which way it's blowing, humidity, rain since 9 am, and pressure, with whether it's rising or falling once there's 3 hours of history. Some stations also give the cloud or weather ("Partly cloudy", "Haze").
- **Nearby** lists the stations closest to you with their temperature, wind and rain. Readings more than 2 hours old are greyed. Tap one to pick it; Nearest on the Now screen goes back.
- **Trend** graphs temperature, wind (with gusts), rain or pressure for the station on Now. The Bureau's file has only the latest reading, so the trend starts when the app does and keeps the last 24 hours.
- **Info** shows your location, which Bureau file it reads, when it was issued, the credit, and opens Setup.

## Setup

The first time it starts, the board opens its own Wi-Fi network, `Local-Weather`. Scan the QR code on the screen or join it from your phone, then fill in:

- your Wi-Fi;
- your rough latitude and longitude (2 decimal places is plenty);
- your time zone, for the clock.

Leave the location blank and the board guesses it from your internet address. Info says when the location is a guess. Everything stays on the board. Setup on the Info screen changes it later.

If the board already knows a Wi-Fi network (from another app on the same Launcher), it joins it straight away and guesses the location.

It covers Australia only.

## How it works

The Bureau publishes one file per state on its anonymous FTP server, with the latest reading from every station in the state, every 10 minutes: `ftp://ftp.bom.gov.au/anon/gen/fwo/IDN60920.xml` for New South Wales and the ACT, `IDV` for Victoria, `IDQ` Queensland, `IDS` South Australia, `IDW` Western Australia, `IDT` Tasmania and `IDD` the Northern Territory. The board picks the file from your location, using rough state borders.

The New South Wales file is about 550 KB, with 200 stations, so the board reads it a line at a time as it arrives and keeps only the readings. It asks every 10 minutes, and again 3 minutes later if the file hasn't changed yet. FTP is plain text, which the board handles more easily than HTTPS.

Many stations around the coast only measure wind, so Now skips stations without a thermometer, or with a reading more than 2 hours old, when choosing the nearest.

## The data

The data is the Bureau's. Its default terms allow downloading and using it for personal use, but not supplying it to anyone else or using it commercially. So each board fetches its own copy for its owner, and this repository holds only code, never data. The app credits the Bureau on the Info screen.

Data (c) Commonwealth of Australia, Bureau of Meteorology. See the Bureau's [copyright notice](https://www.bom.gov.au/copyright) and [anonymous FTP terms](https://www.bom.gov.au/catalogue/anon-ftp.shtml).

## Checking it

`tools/weather_test.cpp` runs the parser and the state borders on the Mac against a saved file:

```bash
c++ -O2 -std=c++17 -I firmware/src tools/weather_test.cpp -o weather_test
curl -s -o IDN60920.xml ftp://ftp.bom.gov.au/anon/gen/fwo/IDN60920.xml
./weather_test -33.87 151.21 IDN60920.xml
```

Over USB serial, `stats` lists the nearest stations, `fetch` asks for the file now, `shot` sends the screen (`python3 tools/screenshot.py /dev/cu.usbmodem1101 out.png`), and `tap X Y` touches it.

## Build

```bash
cd firmware
pio run -t upload
```

It is built to fit a 1.375 MB [Launcher](https://github.com/bmorcelli/Launcher) slot, and the build fails if it doesn't.

## Credits

- Weather data: [Bureau of Meteorology](https://www.bom.gov.au), for personal use.
- Location guess: [ip-api.com](https://ip-api.com).
- Setup page: [WiFiManager](https://github.com/tzapu/WiFiManager).

## Licence

MIT
