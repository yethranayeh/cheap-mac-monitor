# cheap-mac-monitor firmware

Firmware for the ESP32-2432S028 "Cheap Yellow Display" (CYD) that receives the
v1 metrics POST described in [`../docs/protocol.md`](../docs/protocol.md), keeps
the latest sample and a 300-slot history, and shows a small receiver-state
screen built with LVGL 9.6.1 and lvgl_theme_shadcn 0.5.3. This is the receiver
foundation: the overview metrics page is not part of it.

## Files

- `cheap-mac-monitor/cheap-mac-monitor.ino` - the firmware sketch
- `cheap-mac-monitor/metrics.h`, `cheap-mac-monitor/metrics.cpp` - v1 parser and
  sample store (no Arduino dependency)
- `cheap-mac-monitor/improv_serial.h`, `cheap-mac-monitor/improv_serial.cpp` -
  Improv Wi-Fi over serial
- `cheap-mac-monitor/lv_conf.h` - LVGL 9.6.1 configuration
- `cheap-mac-monitor/secrets.h.example` - optional Wi-Fi credentials; copy to
  `secrets.h` in the same folder (ignored by git)
- `../config/TFT_eSPI/User_Setup.h` - TFT_eSPI display setup for this board

## Requirements

- Arduino ESP32 core 3.x (compiled with 3.3.7)
- Arduino libraries: LVGL 9.6.1, lvgl_theme_shadcn 0.5.3, TFT_eSPI,
  XPT2046_Touchscreen
- `arduino-cli` with the `esp32:esp32` platform installed (standalone or the
  copy bundled with the Arduino IDE)

The display setup is passed to TFT_eSPI at compile time from
`config/TFT_eSPI/User_Setup.h`, so the installed TFT_eSPI library does not
need editing.

## Build

Set these once; the upload step reuses the same `BUILD` directory:

```sh
REPO=/path/to/cheap-mac-monitor
ARDUINO_CLI=arduino-cli   # or the arduino-cli bundled with the Arduino IDE
BUILD="${TMPDIR:-/tmp}/cmm-build"
FQBN='esp32:esp32:esp32:PartitionScheme=huge_app,UploadSpeed=460800'
"$ARDUINO_CLI" compile \
  --fqbn "$FQBN" \
  --build-path "$BUILD" \
  --build-property "compiler.cpp.extra_flags=-DUSER_SETUP_LOADED -include $REPO/config/TFT_eSPI/User_Setup.h -DLV_CONF_INCLUDE_SIMPLE -I$REPO/firmware/cheap-mac-monitor" \
  "$REPO/firmware/cheap-mac-monitor"
```

`-DLV_CONF_INCLUDE_SIMPLE` with `-I.../firmware/cheap-mac-monitor` makes LVGL
use the `lv_conf.h` in this repository rather than another copy.
`LV_MEM_SIZE` is set to 44 KiB, chosen to leave static DRAM margin on the
no-PSRAM ESP32; lower it to 40 KiB in `cheap-mac-monitor/lv_conf.h` if a
different core or library set ever overflows the link.

## Flash

`arduino-cli upload` does not compile, and it only finds the binaries through
the build path. With `REPO`, `ARDUINO_CLI`, `BUILD` and `FQBN` still set from
the Build step, after that compile:

```sh
PORT=/dev/cu.usbserial-XXXX   # serial port of the board
"$ARDUINO_CLI" upload -p "$PORT" --fqbn "$FQBN" --build-path "$BUILD" \
  "$REPO/firmware/cheap-mac-monitor"
```

Or compile and flash in one step (`compile --upload`, where `-p` is the port):

```sh
PORT=/dev/cu.usbserial-XXXX
"$ARDUINO_CLI" compile --upload -p "$PORT" \
  --fqbn "$FQBN" \
  --build-path "$BUILD" \
  --build-property "compiler.cpp.extra_flags=-DUSER_SETUP_LOADED -include $REPO/config/TFT_eSPI/User_Setup.h -DLV_CONF_INCLUDE_SIMPLE -I$REPO/firmware/cheap-mac-monitor" \
  "$REPO/firmware/cheap-mac-monitor"
```

A normal upload keeps saved settings (Wi-Fi and theme); a full flash erase
clears them.

## Wi-Fi

At boot the board uses the first network it finds among:

1. Preferences namespace `cmm`, keys `wifi_ssid` and `wifi_pass` (saved by
   Improv over serial)
2. Preferences namespace `crd`, keys `wifi_ssid` and `wifi_pass` (saved by
   older firmware)
3. `WIFI_SSID` and `WIFI_PASSWORD` from `secrets.h` (optional; copy
   `secrets.h.example` to `secrets.h` in the sketch folder)
4. nothing: the screen and HTTP server still run, and Improv can provision a
   network over USB.

A join at boot waits up to 12 s. While offline with credentials the board
retries every 20 s. Once connected it answers on port 80 as `crd.local`
(mDNS `_http._tcp`). SSID and password are never printed on Serial.

Improv Wi-Fi runs over the same USB serial port at 115200 baud: a network sent
by the installer is joined with a 20 s wait, saved to the `cmm` namespace, and
the board restarts; if the join fails, the previous network is restored.

## HTTP reference

Port 80. Use `http://crd.local/` while on Wi-Fi. JSON replies unless noted.

| Method | Path | Description |
| --- | --- | --- |
| POST | `/metrics` | Raw v1 payload, at most 1024 bytes. Replies 200 `{"ok":true}`, or 400/413 `{"ok":false,"err":"..."}`. Rejected requests never refresh last-seen. GET `/metrics` is a 404. |
| GET | `/` | Plain-text status lines: `uptime_s`, `online`, `received`, `last_age_ms`, `accepted`, `rejected_400`, `rejected_413`, `last_status`, `history_slots`, `history_capacity`, `theme`, `wifi`, `ip`, `rssi`, `heap_free`. |
| GET | `/debug` | JSON receiver state and last accepted payload: `online`, `received`, `elapsed_ms`, `accepted`, `rejected_400`, `rejected_413`, `last_status`, `history_slots`, `history_capacity`, `history_bytes`, `last`, `raw`. |
| GET | `/stats` | Plain-text timings and counters: heap, LVGL memory, flush/frame/render/handler timings, UI refreshes, metrics counters, theme, last tap and action, Wi-Fi status and RSSI. |
| GET | `/screen.bmp` | Current screen read back from the display as a 320x240 24-bit bottom-up BMP (230,454 bytes). |
| GET | `/api/settings` | `{"theme":"dark"}` or `{"theme":"light"}`. |
| POST | `/api/settings` | Form or query parameter `theme=dark` or `theme=light`; persisted and applied, replies with the settings JSON. Any other `theme` value returns 400 and the text `theme is dark or light`; missing or unknown parameters are ignored. |

Unknown paths return 404.

Receiver state details:

- A sample is **online** from its accepted POST until 3 s (`3000` ms) pass
  without another accepted POST.
- `elapsed_ms` is the age of the last accepted sample; `last_age_ms` is the same
  age in `/` and `/stats`, and `none` before the first accepted sample.
- In `/debug`, `last` mirrors the normalized sample: `ts`, `seq`,
  `cpu` (`total` with one decimal, `cores`), `mem` (`pct`, `level`, `app`,
  `wired`, `compressed`, `swap_used`, `swap_total`), `disk` (`r`, `w`, `rops`,
  `wops`, `free`, `total`) and `net` (`if`, `rx`, `tx`, `rpk`, `tpk`).
  Unavailable fields are `null`, and a group with no available field is `null`.
  `raw` is the exact last accepted body, JSON-escaped. Both are `null` before
  the first accepted sample.
- `history_slots`/`history_capacity` report filled and total history slots (300).
- When Wi-Fi is down, `/` reports `wifi=down`, `ip=none`, `rssi=none`; `/stats`
  reports `rssi=none`.

## Screen

- Header: title "macOS metrics", a status label (Online, Offline or No data)
  and a theme button (Light in dark mode, Dark in light mode) that toggles the
  zinc palette, persists the choice and logs `theme light` or `theme dark`.
- Online: a latest-values card with CPU, MEM, DISK and NET rows. The NET value
  is `RX <rate> | TX <rate>`; when the sample carries a network interface name,
  a small muted line below it reads `interface <name>`. Missing values show an
  ASCII `-` instead of zero, parts of a row are separated by ` | `, and rates
  are SI (1000-based) with one decimal for KB/s, MB/s and GB/s, and bytes per
  second below 1000.
- Offline (no accepted data for 3 s) or no samples yet: an opaque overlay card
  replaces the latest-values card. It shows "No samples yet. Waiting for the
  host." or "No metrics for N s.", plus "last sample seq N" when the last
  sample carries a sequence number.

## Trying it

```sh
curl -i -X POST --data-binary \
  '{"v":1,"seq":0,"cpu":{"total":10.3,"cores":[5]},"mem":{"pct":40,"level":0},"disk":{"r":1234567,"w":2345678},"net":{"if":"en0","rx":123456,"tx":234567}}' \
  http://crd.local/metrics
curl http://crd.local/debug
```

`tools/fake_sender.py` can send contract scenarios to a board
(`--url http://crd.local/metrics`) or run a mock receiver on `127.0.0.1`; see
`docs/protocol.md`.
