# cheap-mac-monitor firmware

Firmware for the ESP32-2432S028 "Cheap Yellow Display" (CYD) that receives the
v1 metrics POST described in [`../docs/protocol.md`](../docs/protocol.md), keeps
the latest sample and a 300-slot history, and shows a single overview metrics
page (CPU, MEM, DISK, NET) built with LVGL 9.6.1 and lvgl_theme_shadcn 0.5.3.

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
`LV_MEM_SIZE` is set to 48 KiB for the overview widgets and charts, chosen to
leave static DRAM margin on the no-PSRAM ESP32; lower it to 44 KiB in
`cheap-mac-monitor/lv_conf.h` if a different core or library set ever overflows
the link.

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
| GET | `/screen.bmp` | Current screen read back from the display as a 320x240 24-bit bottom-up BMP (230,454 bytes). The readback is streamed in small chunks from the main loop (about 2 s) without waiting for socket space, so POST `/metrics` and the status endpoints keep being served during the transfer; a slow or stalled client only stretches the transfer and does not block them. The display content is held for the transfer so the BMP is one frame; UI refreshes, theme changes and the held transition that fall inside a transfer apply when it ends. |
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

- Header (320x32): title "macOS metrics", a small muted status label and a
  theme button ("Light" in dark mode, "Dark" in light mode). The status label
  reads "Online" while samples keep arriving, "No data" before the first
  accepted sample, and "HELD • <age>" while the screen is frozen. The theme
  button and `/api/settings` use the same saved `theme` key and log
  `theme light` or `theme dark`.
- Held chip: while held, the existing status label is restyled as a solid
  amber pill (no separate object): x=142, y=7, height 18, 8 px horizontal
  padding, circle radius, amber background with amber-on text (`#fbbf24`
  background / `#09090b` text in dark, `#b45309` / `#ffffff` in light). The
  age in the text ticks every second: `Ns` below 100 s, `Nm` below 6000 s,
  else `Nh` (for example "HELD • 3s", "HELD • 1m"). Once online again the
  label returns to the plain muted label at (142, 9) showing "Online".
- Palette: zinc base with blue accent, dark (default) and light palettes built
  with `lv_theme_shadcn_palette_make` (base zinc, accent blue). Switching the
  theme updates the theme, chart series colors, bar fills, stacked segments
  and the destructive level label. Quiet zinc palette copies (`palQuietDark`,
  `palQuietLight`) carry the held-state colours for the card contents; the
  global theme always stays on the normal dark/light palette so the header,
  surfaces and theme button keep the blue accent.
  - Quiet dark: chart `chart[0..2]` `#a1a1aa`, `#71717b`, `#52525c`; primary
    `#52525c`; hero value-dim `#d4d4d8`.
  - Quiet light: chart `chart[0..2]` `#71717b`, `#52525c`, `#3f3f46`; primary
    `#71717b`; hero value-dim `#3f3f46`.

### Layout

- Online: four shadcn CARD cards in a 2x2 grid, non-scrollable and
  non-clickable, pad_all 4 (content box 144 px wide; 100 px tall on top, 80 px
  tall on bottom):
  - CPU: x=4, y=35, w=154, h=110 (top-left)
  - MEM: x=162, y=35, w=154, h=110 (top-right)
  - DISK: x=4, y=148, w=154, h=90 (bottom-left)
  - NET: x=162, y=148, w=154, h=90 (bottom-right)
- Waiting (no accepted sample yet): the four cards are hidden so zero values
  are never shown, and an opaque CARD overlay covers the whole card area
  (x=4, y=35, w=312, h=203). It shows the H1 heading "Offline", the detail "No
  samples yet. Waiting for the host.", and "last sample seq N" only when a
  last sample carries a sequence number. The same overlay and text stay as
  before until the first accepted POST.
- Held/frozen (a sample exists and no accepted POST for 3 s): the four cards
  stay visible showing the last sample and its history charts, and the
  waiting overlay is hidden. A non-layout overlay frame is shown above the
  cards: x=2, y=33, w=316, h=206, 2 px amber border (`#fbbf24` dark,
  `#b45309` light), radius 12, transparent background, non-clickable, created
  last on the screen. It wraps the 2x2 card area without changing any card
  geometry, padding or content position (no layout shift). Entering held from
  online plays a one-shot ~320 ms flash (opacity 0 -> cover, transform scale
  1.012 -> 1.0, cubic-bezier 0.23/1/0.32/1); age ticks and theme switches do
  not replay it. While held, inside the cards only: sparkline chart series and
  MEM stacked segments use the quiet zinc series, bar fills (per-core cells,
  disk free-space bar) use the quiet primary, and the CPU/MEM H2 hero values
  use value-dim. DISK/NET 16 px headlines, small labels, legends and the MEM
  level label (destructive for warning/critical) keep their live colours;
  surfaces, header, theme button and labels keep live colours too. The next
  accepted POST restores the exact live look: frame hidden, chip styling
  removed, "Online", and normal series, bar and hero colours. A theme switch
  while held re-applies the held colours for the new theme without replaying
  the flash. The receiver itself is unchanged (`online=false` at 3000 ms) and
  waiting -> online works as before.

### Sparkline charts and history window

- Four transparent, non-clickable sparkline objects are drawn by an
  `LV_EVENT_DRAW_MAIN` callback instead of `lv_chart`:
  - CPU: 144x30 at (0,32) in the CPU card
  - MEM: 144x20 at (0,30) in the MEM card
  - DISK: 144x18 at (0,37) in the DISK card
  - NET: 144x18 at (0,37) in the NET card
- Six heap-allocated 300-point int32 arrays (CPU total, memory pressure, disk
  read/write, net receive/transmit; 6 x 300 = 7,200 bytes, allocated once at
  setup) hold the values from `MetricsStore`'s 300-slot (5 minute) ring.
  Index 0 is the oldest sample (left edge) and index 299 the newest (right
  edge). The window is aligned right to now: index 0 reads
  `slot_at_offset(now_ms, 299)` and index 299 reads
  `slot_at_offset(now_ms, 0)`. Each chart's current Y maximum (plot units) is
  kept in a global.
- Gap semantics: a missing slot or an unavailable series in a slot is
  `LV_CHART_POINT_NONE` and is never zero-filled. A measured zero plots at the
  bottom row inside the chart.
- Rendering: the draw callback reads the active palette at draw time (the
  quiet palette while held; series colors `chart[0]`/`chart[1]`, faint
  `border` grid lines at top, middle and bottom), maps the 300 slots to the
  pixel columns of the widget width (at
  144 px, column `x` covers slots
  `iStart = (x*300 + 143) / 144` through
  `iEnd = min(299, ((x+1)*300 + 143) / 144 - 1)`, so each column holds 2-3
  contiguous slots and the newest values are in the rightmost column), takes
  the maximum available value per column (skipping gaps), and maps value `v`
  to `y = bottom - (v * (bottom - top) + yMax/2) / yMax`, clamped to
  `[top, bottom]` (`top = coords.y1`, `bottom = coords.y2`). Adjacent columns
  with values are joined by a 2 px line with rounded ends. A column with a
  value but no adjacent predecessor (the first data column or the column
  after a gap) gets a 3x3 dot marker, so isolated samples and measured zeros
  are visible. Empty columns break the line: no line is drawn across gaps,
  and there is no zero-fill. The draw callback does no allocation, logging or
  recursion.
- Charts are refilled and invalidated (`lv_obj_invalidate`) when a new sample
  is accepted, on an online transition, and on a theme switch; not on every
  loop iteration. `applyPaletteToWidgets` invalidates the four chart objects,
  and also runs on held/online transitions and theme switches while held so
  the quiet or live colours show immediately.

### Cards

- CPU (top-left): muted title "CPU"; headline H2 percent from `cpu_total_x10`
  with one decimal (for example `35.2%`, `-` when unavailable); right small
  `<N> cores` when `cpu` with cores is present; CPU total history chart with
  fixed 0-100% scale label `0-100% 5m` on the title row. Below the chart is a
  per-core strip: one cell per core (vertical muted track with primary fill
  proportional to 0..100), one row for up to 16 cores, two rows for 17..32;
  a measured 0 shows only the track, an unavailable core (`0xFF`) shows no
  cell, and the strip is hidden when cores are unavailable. Cells have no
  numeric labels.
- MEM (top-right): muted title "MEM"; headline H2 `mem_pct` with right small
  level name `normal`, `warning` or `critical` (level 0/1/2; warning and
  critical use the destructive color, `-` when unavailable); memory pressure
  history chart with fixed Y 0..100 and scale label `0-100% 5m`; a 144x8
  stacked bar for app/wired/compressed using palette `chart[0..2]`, normalized
  by the sum of available values (a missing field adds 0 width and shows `-`
  in its legend; all missing or all zero leaves the bar empty, with no fake
  data); compact SI legend lines `app <a> wired <w>`, `comp <c>` and
  `swap ...`.
  - Swap: when `swap_total > 0` and used is available,
    `swap <used>/<total>`; when `swap_total == 0` and used is available,
    `swap <used>` (no ratio or division); when swap used or total is missing,
    `swap -`.
- DISK (bottom-left): muted title "DISK"; headline 16 px `R <rate>` from
  `disk_r`; small line `W <rate>` from `disk_w` plus right-aligned
  `<rops>/<wops> op/s` with compact ops; read/write history chart (2 series,
  gap-aware, adaptive Y scale); visible scale label `max <rate> 5m`, or
  `no data 5m` when the window has no values; free-space bar 144x6 whose fill
  is the free fraction `free/total` clamped to 0..100% (no fill when
  `total == 0` or either value is missing, never 0/0) and a small caption
  `free <free> of <total>` when `total > 0`, else `free <free>` or `free -`.
- NET (bottom-right): muted title "NET"; headline 16 px `RX <rate>` from
  `net_rx`; small line `TX <rate>` from `net_tx` plus the interface name
  right-aligned, truncated to at most 10 characters (longer names keep the
  first 8 and add `..`, `-` when unavailable); receive/transmit history chart
  (2 series, gap-aware, adaptive Y scale) with visible scale label
  `max <rate> 5m` or `no data 5m`; small footer `pkts/s <rpk>/<tpk>` with
  compact packet counts.

### Adaptive scale and formatting

- DISK and NET adaptive scale: scan the visible 300-slot window for the
  maximum of the plotted raw series (`r`/`w` or `rx`/`tx`, skipping gaps) and
  pick the smallest nice ceiling from mantissas {1, 2, 5} x 10^n that is at
  least the maximum, with a minimum of 1000 B/s (for example 123456 -> 200000).
  The chart values are int32: the plot factor is 1 when the ceiling is at most
  1,000,000,000, otherwise 1000 (rates reach 1e12); the chart's Y maximum in
  plot units is ceiling / factor. The scale label is
  `max <formatRate(ceiling)> 5m`. If every value in the window is a measured
  zero, the ceiling is 1000 B/s (`max 1.0 KB/s 5m`) and zeros plot at the
  bottom row. If the window has no available values at all, the label is
  `no data 5m` and the Y maximum is 1000 (plot units).
- Rates are SI (1000-based), rounded half-up and carried into the next unit
  at 1000: B/s as an integer below 1000, then KB/s, MB/s, GB/s and TB/s with
  one decimal (for example 1790122 -> `1.8 MB/s`, 3456788 -> `3.5 MB/s`,
  173456 -> `173.5 KB/s`, 123456 -> `123.5 KB/s`, 999960 -> `1.0 MB/s`,
  1e12 -> `1.0 TB/s`).
- Compact SI byte counts (legends) are rounded half-up with carry to the next
  unit: units B, K, M, G, T, P; choose the largest unit whose scaled value is
  below 1000; values below 10 get one decimal, 10 and above are integers, at
  most 5 characters (`0B`, `512B`, `1.2K`, `12K`, `123K`, `1.2M`, `12M`,
  `123M`, `1.2G`, `12G`, `123G`, `1.2T`, `12T`, `123T`, `1.2P`, `9.0P`;
  999.6M rounds to `1.0G`, 12.345G to `12G`, and 2^53 to `9.0P`).
- Compact ops and packet counts are rounded half-up with carry: plain integer
  below 1000, otherwise k, M or G with one decimal below 10 and an integer at
  10 and above (`999`, `1.2k`, `12k`, `123k`, `1.2M`, `1.2G`).
- Missing values everywhere show an ASCII `-`, never 0. When a small-font row
  would overflow the 144 px content box (for example a long rate next to ops),
  the letter spacing is tightened slightly so both texts stay visible.
- Sparklines use palette `chart[0..]` series colors, the memory stacked bar
  uses `chart[0..2]`, and bars (per-core cells, free-space bar) use the theme
  bar track and primary fill. While held, sparklines and the memory stacked
  bar read the quiet palette `chart[0..2]`, bars use the quiet primary fill,
  and the CPU/MEM hero values use value-dim; everything else keeps its live
  colour.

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

When testing on the board, the UI refresh is gated at 250 ms, so wait about
0.5 s after a POST before requesting a screenshot for it to show; `/screen.bmp`
no longer blocks the loop, so a screenshot does not interrupt incoming POSTs.
