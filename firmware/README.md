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
2. `WIFI_SSID` and `WIFI_PASSWORD` from `secrets.h` (optional; copy
   `secrets.h.example` to `secrets.h` in the sketch folder)
3. nothing: the screen and HTTP server still run, and Improv can provision a
   network over USB.

A join at boot waits up to 12 s. While offline with credentials the board
retries every 20 s. Once connected it answers on port 80 as `cheap-mac-monitor.local`
(mDNS `_http._tcp`). SSID and password are never printed on Serial.

Improv Wi-Fi runs over the same USB serial port at 115200 baud: a network sent
by the installer is joined with a 20 s wait, saved to the `cmm` namespace, and
the board restarts; if the join fails, the previous network is restored.

## HTTP reference

Port 80. Use `http://cheap-mac-monitor.local/` while on Wi-Fi. JSON replies unless noted.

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

### Port 81 keep-alive `/metrics`

A second listener on port 81 serves only `POST /metrics` over persistent
connections, so the host can send one sample per second on the same TCP
connection instead of opening a new connection for every sample. Port 80 and
all endpoints above are unchanged.

- Same v1 wire contract, parsing, 1024-byte body limit, statuses and bodies as
  port 80: 200 `{"ok":true}`, 400 `{"ok":false,"err":"..."}`, 413
  `{"ok":false,"err":"body too large"}`. Accepted and rejected requests update
  the same store, `lastRaw`, counters and last-seen time as port 80.
- HTTP/1.1 keep-alive: sequential requests on one connection, one request in
  flight (no pipelining). Replies include `Content-Type: application/json`,
  `Content-Length` and `Connection: keep-alive`, or `Connection: close` when
  the request sent `Connection: close`, for HTTP/1.0, and on errors. An idle
  connection is closed after 10 s.
- Up to 4 simultaneous clients; connections beyond that are closed
  immediately.
- A `POST /metrics` whose `Content-Length` is over 1024 gets 413 and the
  connection closes. Malformed framing (including chunked transfer encoding,
  bad or duplicate `Content-Length`, oversized headers) gets 400 text
  `bad request` and closes. Any other method or path, including GET
  `/metrics`, gets 404 text `not found` and closes. Bytes pipelined past one
  request close the connection after that request's reply.
- Accept, receive and send are non-blocking and the listener is serviced from
  the main loop on every iteration, including during a `/screen.bmp` stream.
  The listener stays bound across Wi-Fi reconnects and is reopened if lost.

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

- Header (320x20, background surface): 14 px title "macOS metrics" at x=8
  (label y=1, which puts the glyph top at the prototype's 4 px line), a small
  muted status label right-aligned with its right edge at x=286, and a 20x20
  theme button at (296, 0). The status label reads "Online" while samples keep
  arriving, "No data" before the first accepted sample, and "HELD • <age>"
  while the screen is frozen. Both status states share the same right edge
  (LVGL `LV_ALIGN_TOP_RIGHT` with offset -34): the plain muted label sits at
  y=2 (label box, glyph top 5), and the held pill at y=1. The theme button is
  the blue shadcn DEFAULT button, icon-only with no text label: a 10x10 circle
  icon drawn with a 2 px `primary_fg` ring and left half filled in
  `primary_fg` on the button's `primary` background (right half left
  `primary`), centered in the button. The button stays clickable, uses the same saved `theme` key as
  `/api/settings` and logs `theme light` or `theme dark`.
- Held chip: while held, the existing status label is restyled as a solid
  amber pill (no separate object): right edge x=286, y=1, height 18, 8 px
  horizontal padding (2 px top pad), circle radius, amber background with
  amber-on text (`#fbbf24` background / `#09090b` text in dark, `#b45309` /
  `#ffffff` in light). The age in the text ticks every second: `Ns` below
  100 s, `Nm` below 6000 s, else `Nh` (for example "HELD • 3s", "HELD • 1m").
  Once online again all local styles are removed and the label returns to the
  plain muted label right-aligned at (right edge 286, y=2) showing "Online".
- Palette: zinc base with blue accent, dark (default) and light palettes built
  with `lv_theme_shadcn_palette_make` (base zinc, accent blue). The Flood tone
  rule is: blue = normal data (the shipped blue chart ramp and primary bars),
  amber = warning, red = critical, grey = held data / tracks / grid. Normal
  live cards keep the blue palette; a warning or critical card applies its
  state colours to every data mark in that card while its surface and border
  stay zinc. Quiet zinc palette copies (`palQuietDark`, `palQuietLight`) carry
  the held-state colours for the card contents; the global theme always stays
  on the normal dark/light palette so the header, surfaces and theme button
  keep the blue accent.
  - State rules: MEM from native `mem_level` (1 warning, 2 critical); CPU
    total >= 80.0% warning, >= 95.0% critical (`cpu_total_x10` >= 800 / 950);
    DISK free fraction over total < 10% warning, < 5% critical when free and
    total are available and `total > 0` (exact fractions, not the floored bar
    percentage); NET has no risky state and stays blue; unavailable values get
    no warning or critical state.
  - State ink: warning `#fbbf24` dark / `#b45309` light; critical `#ff6467`
    dark / `#e7000b` light. State ramp c0/c1/c2: warning `#fde68a`, `#fbbf24`,
    `#d97706` dark / `#f59e0b`, `#d97706`, `#b45309` light; critical `#ffa2a2`,
    `#ff6467`, `#e7000b` dark / `#ff6467`, `#e7000b`, `#c10007` light. State bar
    fills: warning `#f59e0b` dark / `#d97706` light; critical `#ef4444` dark /
    `#e7000b` light.
  - Quiet dark: chart `chart[0..2]` `#a1a1aa`, `#71717b`, `#52525c`; primary
    `#52525c`; hero value-dim `#d4d4d8`.
  - Quiet light: chart `chart[0..2]` `#71717b`, `#52525c`, `#3f3f46`; primary
    `#71717b`; hero value-dim `#3f3f46`.

### Layout

The Glance layout: 20 px header, four shadcn CARD cards in a 2x2 grid, 154 px
wide, non-scrollable and non-clickable, pad_all 4 (content box 144 px wide; 98
px tall on top, 90 px tall on bottom). Prototype coordinates below are inside
that content box (card top-left + 5 px border/pad):
- CPU: x=4, y=24, w=154, h=108 (top-left)
- MEM: x=162, y=24, w=154, h=108 (top-right)
- DISK: x=4, y=136, w=154, h=100 (bottom-left)
- NET: x=162, y=136, w=154, h=100 (bottom-right)
- Waiting (no accepted sample yet): the four cards are hidden so zero values
  are never shown, and an opaque CARD overlay covers the whole card area
  (x=4, y=24, w=312, h=212). It shows the H1 heading "Offline" at (14, 18),
  the detail "No samples yet. Waiting for the host." at (14, 62) wrapped to
  284 px, and "last sample seq N" at (14, 104) only when a last sample carries
  a sequence number. The same overlay and text stay as before until the first
  accepted POST.
- Held/frozen (a sample exists and no accepted POST for 3 s): the four cards
  stay visible showing the last sample and its history charts, and the
  waiting overlay is hidden. A non-layout overlay frame is shown above the
  cards: x=2, y=22, w=316, h=216, 2 px amber border (`#fbbf24` dark,
  `#b45309` light), radius 12, transparent background, non-clickable, created
  last on the screen. It wraps the 2x2 card area without changing any card
  geometry, padding or content position (no layout shift), and starts below
  the 20 px header so it never covers the title, status chip or theme button.
  Entering held from online plays a one-shot ~320 ms flash (opacity 0 ->
  cover, transform scale 1.012 -> 1.0, cubic-bezier 0.23/1/0.32/1); age ticks
  and theme switches do not replay it. While held, inside the cards only:
  sparkline chart series and MEM stacked segments drop any state hue to the
  quiet zinc series, bar fills (per-core cells, disk free-space bar) use the
  quiet primary, and the CPU/MEM 24 px hero values use value-dim; DISK R/W
  lines return to the normal foreground. State words, the MEM level label
  (warning amber, critical red) and the free caption keep their live hue;
  surfaces, header, theme button and labels keep live colours too. The next
  accepted POST restores the exact live Flood look: frame hidden, chip
  styling removed, "Online", and normal or state series, bar and hero colours.
  A theme switch while held re-applies the held colours for the new theme
  without replaying the flash. The receiver itself is unchanged
  (`online=false` at 3000 ms) and waiting -> online works as before.

### Sparkline charts and history window

- Four transparent, non-clickable sparkline objects are drawn by an
  `LV_EVENT_DRAW_MAIN` callback instead of `lv_chart`:
  - CPU: 144x36 at (0,41) in the CPU card
  - MEM: 144x28 at (0,41) in the MEM card
  - DISK: 144x24 at (0,44) in the DISK card
  - NET: 144x34 at (0,44) in the NET card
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
- Rendering: the draw callback reads the active palette and card state at draw
  time (blue `chart[0]`/`chart[1]` normal live; the card's state ramp c0/c1
  while warning/critical live; the quiet palette while held; faint `border`
  grid lines at top, middle and bottom), maps the 300 slots to the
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
  and also runs on held/online transitions and theme switches so the quiet or
  live colours show immediately. `applyCardToneStyles` applies the Flood state
  colours to the other card widgets on each sample refresh and on palette or
  held/online transitions without invalidating the charts.

### Cards

Positions are inside the card content box (see Layout).
- CPU (top-left): muted title "CPU" at (0,0); 12 px state word right-aligned
  in the 144 px content box at y=0 (`warning` or `critical` in state ink,
  hidden when normal); 24 px hero value at (0,13) from `cpu_total_x10` with
  one decimal (for example `70.3%`, `-` when unavailable; theme H1 role,
  foreground normal, state ink in warning/critical live, value-dim held); CPU
  total history chart 144x36 at (0,41) with fixed 0-100% scale (blue normal,
  state c0 warning/critical live, quiet grey held). Per-core strip at y=83,
  height 12: a single row of up to 32 cells, one cell per core (vertical muted
  track with fill proportional to 0..100; primary blue normal, state bar fill
  warning/critical live, quiet primary held). Cell width is
  `cellW = min(12, floor((144 - (n-1)*2) / n))` for `n = core_count` (clamped
  to 1..32), cell `k` at `x = k*(cellW + 2)`; 10 cores give 12x12 cells 14 px
  apart and more cores shrink to fit one row (32 cores -> 2 px cells). A
  measured 0 shows only the track, an unavailable core (`0xFF`) shows no cell,
  and the strip is hidden when cores are unavailable. Cells have no numeric
  labels. No "N cores" label and no scale label.
- MEM (top-right): muted title "MEM" at (0,0); 24 px hero value at (0,13)
  (`mem_pct`; foreground normal, state ink warning/critical live, value-dim
  held); level name at right-aligned y=19 in the 144 px content box: `normal`,
  `warning` or `critical` (level 0/1/2; normal muted, warning amber, critical
  red, `-` when unavailable; keeps its hue while held); memory pressure
  history chart 144x28 at (0,41) with fixed Y 0..100 (blue normal, state c0
  warning/critical live, quiet grey held); a 144x10 stacked bar at (0,74) for
  app/wired/compressed using palette `chart[0..2]` normal, the state ramp
  c0/c1/c2 while warning/critical live and the quiet ramp while held,
  normalized by the sum of available values (a missing field adds 0 width; all
  missing or all zero leaves the bar empty, with no fake data). No scale label
  and no legend lines: the app/wired, comp and swap text lines and their
  formatting code are gone.
- DISK (bottom-left): muted title "DISK" at (0,0); 12 px state word
  right-aligned at y=0 (`warning`/`critical` in state ink, hidden normal);
  16 px headline `R <rate>` at (0,12) from `disk_r`; 12 px line `W <rate>` at
  (0,29) from `disk_w` (both foreground normal and held, state ink
  warning/critical live); read/write history chart 144x24 at (0,44) (2 series
  using blue chart[0]/chart[1] normal, state c0/c1 warning/critical live, quiet
  grey held; gap-aware, adaptive Y scale); free-space bar 144x6 at (0,71)
  whose fill is the free fraction `free/total` clamped to 0..100% (primary
  blue normal, state bar fill warning/critical live, quiet primary held; no
  fill when `total == 0` or either value is missing, never 0/0); 12 px caption
  at (0,78) `free <free> of <total>` when `total > 0`, else `free <free>` or
  `free -` (foreground normal, state ink warning/critical live and held). No
  ops/s label and no scale label.
- NET (bottom-right): muted title "NET" at (0,0); 16 px headline
  `RX <rate>` at (0,12) from `net_rx`; 12 px line `TX <rate>` at (0,29) from
  `net_tx`; receive/transmit history chart 144x34 at (0,44) (2 series,
  gap-aware, adaptive Y scale; blue normal, quiet grey held; no risky state).
  The interface label and the pkts/s footer are gone, as is the scale label.

### Adaptive scale and formatting

- DISK and NET adaptive scale: scan the visible 300-slot window for the
  maximum of the plotted raw series (`r`/`w` or `rx`/`tx`, skipping gaps) and
  pick the smallest nice ceiling from mantissas {1, 2, 5} x 10^n that is at
  least the maximum, with a minimum of 1000 B/s (for example 123456 -> 200000).
  The chart values are int32: the plot factor is 1 when the ceiling is at most
  1,000,000,000, otherwise 1000 (rates reach 1e12); the chart's Y maximum in
  plot units is ceiling / factor. The ceiling scales the chart only; no scale
  label is shown on screen. If every value in the window is a measured zero,
  the ceiling is 1000 B/s and zeros plot at the bottom row. If the window has
  no available values at all, the Y maximum is 1000 (plot units).
- Rates are SI (1000-based), rounded half-up and carried into the next unit
  at 1000: B/s as an integer below 1000, then KB/s, MB/s, GB/s and TB/s with
  one decimal (for example 1790122 -> `1.8 MB/s`, 3456788 -> `3.5 MB/s`,
  173456 -> `173.5 KB/s`, 123456 -> `123.5 KB/s`, 999960 -> `1.0 MB/s`,
  1e12 -> `1.0 TB/s`).
- Compact SI byte counts (disk free caption) are rounded half-up with carry
  to the next unit: units B, K, M, G, T, P; choose the largest unit whose
  scaled value is below 1000; values below 10 get one decimal, 10 and above
  are integers, at most 5 characters (`0B`, `512B`, `1.2K`, `12K`, `123K`,
  `1.2M`, `12M`, `123M`, `1.2G`, `12G`, `123G`, `1.2T`, `12T`, `123T`, `1.2P`,
  `9.0P`; 999.6M rounds to `1.0G`, 12.345G to `12G`, and 2^53 to `9.0P`).
- Missing values everywhere show an ASCII `-`, never 0.
- Sparklines use palette `chart[0..]` series colours normal live; a warning
  or critical card uses its state ramp c0/c1 instead (Flood), and MEM's
  stacked bar uses the state ramp c0/c1/c2. Bars (per-core cells, free-space
  bar) use the theme bar track and primary fill normal, the state bar fill
  warning/critical live. While held, sparklines and the memory stacked bar
  read the quiet palette `chart[0..2]`, bars use the quiet primary fill, the
  CPU/MEM hero values use value-dim, and DISK R/W lines use the normal
  foreground; state words, MEM level label and free caption keep their live
  hue.

## Trying it

```sh
curl -i -X POST --data-binary \
  '{"v":1,"seq":0,"cpu":{"total":10.3,"cores":[5]},"mem":{"pct":40,"level":0},"disk":{"r":1234567,"w":2345678},"net":{"if":"en0","rx":123456,"tx":234567}}' \
  http://cheap-mac-monitor.local/metrics
curl http://cheap-mac-monitor.local/debug
```

`tools/fake_sender.py` can send contract scenarios to a board
(`--url http://cheap-mac-monitor.local/metrics`) or run a mock receiver on `127.0.0.1`; see
`docs/protocol.md`.

When testing on the board, the UI refresh is gated at 250 ms, so wait about
0.5 s after a POST before requesting a screenshot for it to show; `/screen.bmp`
no longer blocks the loop, so a screenshot does not interrupt incoming POSTs.
