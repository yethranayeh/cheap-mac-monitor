# cheap-mac-monitor

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/branding/banner-dark.svg">
    <img title="cheap-mac-monitor banner" src="assets/branding/banner-light.svg" alt="Cheap Mac Monitor banner" width="560">
  </picture>
</p>

<p align="center">
  <img title="cheap-mac-monitor overview" src="assets/screenshots/overview-dark-light.png" alt="cheap-mac-monitor overview page on the CYD display in dark and light mode" width="640">
</p>

A desk display that shows realtime macOS CPU, memory, disk and network activity on a [Cheap Yellow Display](https://github.com/witnessmenow/ESP32-Cheap-Yellow-Display) (CYD, ESP32-2432S028) board.

I also have a sibling project [cheap-rex-display](https://cheap-rex-display.pages.dev/) that shows coding-agent status on the same CYD board.

## What it shows

An overview with four cards:

- **CPU**: current load, a history sparkline, and a per-core row
- **MEM**: pressure value and level, a sparkline, and an app/wired/compressed bar
- **DISK**: read and write rates, a sparkline, and a free-space bar
- **NET**: receive and transmit rates, and a sparkline

When no accepted POST arrives for 3 seoconds, the last sample stays on screen with status indicators until the next accepted POST arrives.

## What you need

- A Cheap Yellow Display (ESP32-2432S028) board
- A USB cable to flash the board
- A Mac on the same Wi-Fi network

## Flash the firmware

You need [arduino-cli](https://arduino.github.io/arduino-cli/latest/installation/) with the ESP32 Arduino core 3.3.7 and TFT_eSPI 2.5.43, XPT2046_Touchscreen 1.4, LVGL 9.6.1 and lvgl_theme_shadcn 0.5.3 libraries.

```sh
URL=https://espressif.github.io/arduino-esp32/package_esp32_index.json
arduino-cli core update-index --additional-urls $URL
arduino-cli core install esp32:esp32@3.3.7 --additional-urls $URL
arduino-cli lib install "TFT_eSPI@2.5.43"
arduino-cli lib install "XPT2046_Touchscreen@1.4"
```

Install LVGL 9.6.1 and lvgl_theme_shadcn 0.5.3 into the Arduino libraries folder.

Find the board's port with `arduino-cli board list`, then compile and upload:

```sh
REPO=/path/to/cheap-mac-monitor
PORT=/dev/cu.usbserial-XXXX
arduino-cli compile --upload -p "$PORT" \
  --fqbn 'esp32:esp32:esp32:PartitionScheme=huge_app,UploadSpeed=460800' \
  --build-path "${TMPDIR:-/tmp}/cmm-build" \
  --build-property "compiler.cpp.extra_flags=-DUSER_SETUP_LOADED -include $REPO/config/TFT_eSPI/User_Setup.h -DLV_CONF_INCLUDE_SIMPLE -I$REPO/firmware/cheap-mac-monitor" \
  "$REPO/firmware/cheap-mac-monitor"
```

Wi-Fi: copy `firmware/cheap-mac-monitor/secrets.h.example` to `secrets.h` and fill in your network, or provision the board over USB with [Improv](https://www.improv-wifi.com/). The board joins 2.4 GHz networks only.

Other CYD variants may need different `config/TFT_eSPI/User_Setup.h` settings. Be sure to check [`firmware/README.md`](firmware/README.md) for full build and firmware details.

## Run the collector

On the Mac:

```sh
python3 host/collector.py --url http://cheap-mac-monitor.local:81/metrics
```

It sends one JSON sample per second over your local network. Without `--url` or with `--print` it prints the samples instead. `--help` lists the options. See [`docs/protocol.md`](docs/protocol.md) for the wire contract.

## Troubleshooting

- **Upload fails or the port is busy**: upload at 460800 and close any serial
  monitor first.
- **Blank screen or wrong colours**: likely another CYD variant. Start with
  `config/TFT_eSPI/User_Setup.h`.
- **Board never joins Wi-Fi**: the ESP32 only joins 2.4 GHz networks.
- **Board shows HELD**: the collector is not running or cannot reach the board.

## License

MIT, see [LICENSE](LICENSE).
