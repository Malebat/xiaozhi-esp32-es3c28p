# LCDWiki ES3C28P

ESP32-S3 (N16R8) board with ILI9341V SPI LCD, FT6336G capacitive touch,
ES8311 audio, WS2812 LED, battery ADC and microSD (SDMMC 4-bit).

## Pin map

| Function | Pins |
| --- | --- |
| Audio I2S | MCLK 4, BCLK 5, WS 7, DIN 6, DOUT 8 |
| Audio amplifier enable | IO1 (active low) |
| I2C (ES8311 + FT6336G) | SDA 16, SCL 15 |
| LCD SPI | SCLK 12, MOSI 11, CS 10, DC 46 |
| Backlight | IO45 (PWM) |
| Touch | RST 18, INT 17, address 0x38 |
| RGB LED | IO42 (WS2812) |
| microSD | CLK 38, CMD 40, D0 39, D1 41, D2 48, D3 47 |
| Battery ADC | IO9 (ADC1_CH8), 200k/200k divider, multiplier 2.0 |
| BOOT button | IO0 |

CHRG/STDBY of TP4054 is not connected to a GPIO, so charging is inferred in
software and is less reliable than a hardware status pin.

IO45 and IO46 are strapping pins; the board keeps both LOW at reset and the
external circuit does not interfere with ESP32-S3 boot.

## Build

From the repository root with ESP-IDF v6.1.1 exported:

```sh
python scripts/build.py lcdwiki/es3c28p --name es3c28p
```

The build produces `build/merged-binary.bin`.

## Status bar and telemetry (Stage 2)

`Es3c28pDisplay` extends the stock top bar with two labels that inherit the
screen font/color, so they survive runtime font/theme changes:

- numeric battery charge only (`Es3c28pDisplay: Telemetry: battery=...`); the
  stock battery icon label is hidden and cleared, so the percentage is the only
  battery indicator;
- ESP32-S3 die temperature next to the Wi-Fi icon (`chip=...°C`). The Wi-Fi icon
  is raised 4 px in the flex top bar via `margin_top=-4` / `margin_bottom=+4`;
  the temperature label keeps its original height via a compensating `+4` y
  offset when aligned to the icon.

Battery and temperature are refreshed every 15 seconds (`TELEMETRY_UPDATE_INTERVAL_MS`);
between refreshes cached values stay on screen. The internal temperature sensor
is configured for 20–100 °C (the ESP32-S3 die sensor is not an ambient
thermometer and is typically 10–20 °C above room temperature under load). If
installation or a read fails, the temperature label is hidden and
`GetTemperature()` returns `false`, so `self.get_device_status` omits
`chip.temperature`. Verified visually on hardware: battery icon absent, numeric
percentage shown, Wi-Fi icon raised, temperature and clock unchanged. Verified
via the server tool `self.get_device_status`: the returned JSON contains
`"chip":{"temperature":<value>}` together with battery, network and
audio/screen fields; during a ~50 s dialog the reading rose from 35 °C idle to
42–45 °C and fell back to 36 °C after idle.

## Known limitations (Stage 1/2)

- Wi-Fi provisioning uses the stock hotspot portal: with no saved network the
  board starts an open AP (`Xiaozhi-<softAP MAC>`; observed `Xiaozhi-644D`,
  while the station hostname is `Xiaozhi-644C`) and serves the config page at
  `http://192.168.4.1`. Verified: first boot without saved credentials shows
  the portal alert, phone selects a network, credentials are saved to NVS and
  the board connects; after reboot it reconnects automatically without
  starting the AP. If a phone shows an old cached portal page (404 on
  `/reboot`, `Failed to fetch`), open it in a private window or clear cache.

- Touch is polled from the LVGL task (`int_gpio_num = GPIO_NUM_NC`) and uses
  `x_max=240`, `y_max=320` with `swap_xy` + `mirror_y` to map the FT6336G's
  portrait coordinates to the 320x240 landscape display.
- Single tap toggles chat from anywhere on the screen via an LVGL pointer
  input-device callback. Double tap and backlight toggle are planned for
  Stage 3.
- microSD mount is non-fatal; a missing or invalid card does not stop boot.
  It starts at the SDMMC probing frequency; high speed is for later validation.
  Verified: 4-bit mount, root directory listing (`System Volume Information/`,
  `scream_in_life.mp3`), reading the existing MP3 (9,348,797 bytes, valid ID3
  header) and write/read/remove of a test file. Boot without a card is verified:
  mount fails with `ESP_ERR_TIMEOUT`, warnings are logged and the board still
  reaches `idle`. Hot reinsertion is implemented: a background task checks a
  mounted card every 5 s (`SDCARD_REMOUNT_INTERVAL_MS`) and unmounts it when it
  disappears, or retries mounting while no card is present. Repeated failed
  probes are quiet; only the first miss is logged at warning level. Verified:
  insert while running -> `SD card auto-mounted`, remove -> `SD card removed`,
  reinsert -> mounted again, without reboot or panic. There is no on-screen SD
  status yet, and open file handles are not protected against removal yet.
- Open file handles are not yet guarded against card removal; this must be
  handled when the SD player is added.
- RGB LED is driven by the board-local `Es3c28pLed` (WS2812 on IO42) at
  90% default brightness (`LED_BRIGHTNESS_PERCENT`): blue for boot/connecting,
  red for listening, green for speaking/notifications, blinking while
  activating/upgrading, off in idle. Verified visually on hardware. Manual
  color/brightness control (voice/MCP) is planned for Stage 6.
