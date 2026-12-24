<!-- README-I18N:START -->
**English** | [Русский](./README_ru.md)
<!-- README-I18N:END -->

# An MCP-based assistant for ES3C28P board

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

The build produces `build/merged-binary.bin`. `config.json` fixes the OTA
identity (`manufacturer: lcdwiki`, `type: es3c28p`, build name `es3c28p`) and
the variant flags (octal 8 MB PSRAM at 80 MHz, WeChat message bubbles); the
board is auto-discovered by `scripts/build.py`.

### Flashing the board

With the board on COM5 (USB-Serial/JTAG) and ESP-IDF v6.1.1 exported:

```powershell
$env:IDF_TARGET = 'esp32s3'
idf.py -p COM5 flash
```

The build/flash command changes the local `sdkconfig`/build state; rebuild via
`python scripts/build.py lcdwiki/es3c28p --name es3c28p` before flashing a
release. Automatic OTA installation is disabled (see below); firmware updates
are installed manually over USB.

### Voice/MCP control summary

| Capability | Tool / action |
| --- | --- |
| Chat | single tap, BOOT button, wake word `Hi,ESP` (`wn9_hiesp`) |
| Backlight | double tap, or `self.screen.set_brightness` |
| Volume | top-right button/panel, or `self.audio_speaker.set_volume` |
| Status/telemetry | top bar: clock/status, Wi-Fi, battery %, CPU temperature; `self.get_device_status` |
| Weather (SPb) | idle card from Open-Meteo (auto refresh) |
| microSD player | music-note button/panel, `self.sd.*` tools |
| RGB LED | `self.led.set_color`, `self.led.set_brightness`, `self.led.turn_off`, `self.led.set_auto`, `self.led.status` |
| News headlines | `News.GetHeadlines` (voice: «Что нового?») |

Detailed behavior, verification logs and limitations follow.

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

## Touch UX: messenger style, backlight, volume (Stage 3)

`config.json` enables `CONFIG_USE_WECHAT_MESSAGE_STYLE=y`, so chat messages are
rendered as user/assistant/system bubbles in a scrollable chat area. The stock
WeChat layout centres the assistant emotion image over the bubbles, which
covers the text on 320x240; `Es3c28pDisplay::SetEmotion()` suppresses that
overlay (the emotion objects stay allocated and hidden so `SetTheme` and
`ShowEmotion` never touch deleted widgets).

`Es3c28pDisplay` adds touch and audio controls on top of the stock UI:

- **Single tap** anywhere outside the volume controls waits for a 350 ms window
  and then calls `Application::ToggleChatState()`; **double tap** within the
  window toggles the backlight and does not start a dialog. Taps are detected
  from the LVGL pointer device's `LV_EVENT_SHORT_CLICKED`, so a scroll/drag or a
  long press is not counted as a tap.
- **Backlight toggle** calls `Backlight::SetBrightness(0)` (non-permanent, NVS
  is not overwritten with 0) and restores the remembered brightness saved from
  the `display`/`brightness` setting (default 75), falling back to the current
  brightness. Touch remains active while the backlight is off. A brightness
  change made externally (voice / MCP) is reconciled by `UpdateStatusBar()`.
- **Volume button** (speaker glyph) is a screen-level widget in the top-right
  corner, aligned at `LV_ALIGN_TOP_RIGHT, -7, 3`, so the full-width status bar
  does not swallow its taps; the battery percentage is shifted left by 33 px
  to leave room for it. Tapping it opens/closes a bottom panel with the current
  percentage, a close button, a mute toggle and a 0–100 slider.
- **Slider/mute** call `AudioCodec::SetOutputVolume()`, which persists the
  value in NVS. Slider changes are throttled (100 ms, plus 0/100 endpoints)
  and the final value is applied on release; mute remembers the last non-zero
  volume. `UpdateStatusBar()` polls the codec and refreshes the icon, percentage
  and slider when volume changes externally (e.g. `self.audio_speaker.set_volume`),
  while the slider is not being dragged. Taps and slider drags inside the panel
  are excluded from the chat tap recognizer, and a tap outside an open panel
  closes it without toggling chat or backlight.
- **BOOT button** keeps its stock behaviour (toggle chat; Wi-Fi configuration at
  startup).

Verified on hardware (COM5 log): messenger bubbles and scrolling; single tap
after the window toggles `idle <-> connecting/listening`; double tap logs
`Backlight off (saved brightness 40%)` / `Backlight restored to 40%` without a
dialog state change; volume slider/mute produce `Set output volume` calls and
survive a reboot (32% synced after boot); voice `set_volume` updates the UI
(`Volume synced from codec: 70%`); tapping outside the panel logs
`Tap outside volume panel: panel closed`; no panic/watchdog over reboots.
Limitation: stock `AudioCodec::Start()` clamps a persisted volume of 0 to 10 at
boot, so a mute state is not preserved across reboot (use the slider value,
e.g. 1–100, or mute again after boot).

## microSD audio playback (Stage 5)

- `SdCard` (`sd_card.h/.cc`) now owns a recursive mutex around mount/unmount and
  file access, lists directories (`ListDir`, recursive `ListAudioFiles` and
  `ListDirs` for `.wav`/`.mp3` up to 2 folder levels below `/sdcard`, up to 64
  entries) and raises FATFS `max_files` to 8. The hot-remount task asks the
  player to stop and waits for its file to close before unmounting, then
  notifies the player after auto-mounting.
- `AudioService` (`audio_service.h/.cc`) has a `LocalPcmSource` interface
  consumed by the existing output task (20 ms chunks, 24 kHz mono). Starting a
  local source clears server/Opus queues and resets the decoder; incoming
  server audio, `PlaySound()`, `ResetDecoder()`, `Stop()` and leaving idle via
  `Application::HandleStateChangedEvent()` interrupt the local source and invoke
  the board's callback so the player stops. The output task is still the only
  code that writes to the codec.
- `SdAudioPlayer` (`sd_audio_player.h/.cc`) runs a dedicated `sd_player` task
  (8 KB stack) with an 8-entry command queue (`play`, `pause`, `resume`,
  `toggle pause`, `stop`, `next`, `refresh`, `card removed`). It supports:
  - WAV PCM16 with 16/24 kHz (and other 8–48 kHz) mono/stereo, stereo mixed to
    mono and resampled to the 24 kHz codec output with `esp_ae_rate_cvt`;
  - MP3 via `esp_audio_simple_dec` (ID3v2 tag skipped, 44.1/48 kHz decoded,
    stereo mixed and resampled to 24 kHz);
  - a 1-second PCM ring buffer in PSRAM (falls back to internal RAM) with a
    0.3 s prebuffer; `ReadPcm()` only copies from this ring, never touches SD;
  - duration/progress/state reporting and error handling for missing/corrupt
    files, empty playlists and removed cards. A `TogglePause` command decides
    from the player's own state (`Playing→Paused`, `Paused→Playing`,
    `Stopped/Error→play last selected track`) so the screen button cannot
    desync from actual playback; `Stop` always runs idempotent cleanup;
  - playback modes: `single` (stop after the current file), `sequential` (play
    all audio files in the SD folder in alphabetical order, auto-advancing at
    end of file) and `random` (pick a random file from all audio files on the
    SD card and continue with random auto-advance). Folders are supported up to
    2 levels deep; a playback context (`playlist_`) is built from a selected
    folder (`play_all(folder)` / `play_random(folder)`) or from all files.
    Playback requests made during a voice dialog (`listening`/`speaking`) are
    queued and start automatically when the device returns to idle.
- Board (`es3c28p.cc`) starts the player, wires status/track callbacks through
  `Application::Schedule()` into the display, registers MCP tools
  `self.sd.list_files`, `self.sd.play` (`file` optional), `self.sd.pause`,
  `self.sd.resume`, `self.sd.stop`, `self.sd.next`, `self.sd.status`,
  `self.sd.set_mode` (`single`/`sequential`/`random`), `self.sd.play_all`
  (optional `folder`) and `self.sd.play_random` (optional `folder`); tool
  callbacks only enqueue commands. `self.sd.list_files` returns `files` as
  relative paths (e.g. `Rock/song.mp3`) and `folders` up to depth 2; `play`
  accepts relative paths. Wires the AudioService interrupt callback.
- Display (`es3c28p_display.h/.cc`) adds a top-bar music-note button between
  battery and volume (battery shifted left) and a modal player panel (300x194,
  below the top bar) with track title, elapsed/total time, state, scrollable
  audio-file list, play/pause, stop, next, mode (cycles `1`/`ALL`/`RND`) and
  close buttons. Player panel text uses the compact 14 px Noto Sans basic font
  with width-based ellipsis for long names. The panel and volume panel are
  mutually exclusive, hide the weather card, ignore chat tap recognition
  inside the panel, close on outside tap, close when leaving idle and auto-hide
  after 2 minutes without interaction (playback continues, weather returns).
  The top-bar clock/status slot is shifted 16 px left and the CPU temperature
  label 1 px right per design review. The audio list shows relative paths
  (`Folder/file.mp3`) so files in subfolders are selectable from the panel.

Folder scan verified with temporary folders `/sdcard/tf_a`, `tf_a/tf_b`,
`tf_a/tf_b/tf_c`: `ListAudioFiles` found the 3 files in root/level-1/level-2
and skipped the level-3 file; `play_all("tf_a")` auto-advanced
`tf_a/a1.wav -> tf_a/a2.wav -> tf_a/tf_b/b1.wav` then stopped; explicit
`play("tf_a/tf_b/b1.wav")` worked; temporary files/folders were removed.

Verified on hardware: temporary WAV fixtures (16 kHz mono, 24 kHz stereo,
16 kHz stereo) and `scream_in_life.mp3` (9.35 MB, 44.1 kHz, ID3v2) played with
correct format/resampling; pause/resume/toggle (including pause then resume of
the same track from the same position), stop, next, mode cycling and
missing-file error/replay after error work; voice/MCP playback requested during
a dialog is queued and starts automatically after returning to idle; the
assistant lists files and folders via `self.sd.list_files`; simulated
`SD card removed` stops playback with an error and
`AudioService::InterruptLocalPcmSource()` stops the player; the player task
reduces free SRAM to roughly 98–107 KB while active but stays stable across
repeated tracks, with no panics/asserts. Temporary test WAV files were removed
from the card by a cleanup build; the final build was re-flashed and verified
at boot. Starting with Stage 5, folder scans were verified with temporary
folders (removed afterwards); a real user folder layout and physical card
extraction / wake-word interruption remain to be checked on the card.

## Saint Petersburg weather on the idle screen (Stage 4)

`WeatherService` (`weather_service.h/.cc`) runs a dedicated FreeRTOS task
(`weather`, 8192-byte stack, priority 2), so HTTP/TLS and JSON parsing never run
on the LVGL, application or Wi-Fi event task:

- Source: Open-Meteo, no API key, coordinates 59.9343 / 30.3351, timezone
  `Europe/Moscow`, metric units (`wind_speed_unit=ms`); requests current
  temperature, apparent temperature, WMO weather code, wind speed and
  direction (`wind_speed_10m`, `wind_direction_10m`) and daily min/max
  (`forecast_days=1`).
- Parsing uses `cJSON`; WMO codes map to one of clear / partly cloudy /
  cloudy / fog / rain / snow / thunder icon shapes drawn with small LVGL
  objects. Wind speed is shown with an 8-point compass direction (e.g.
  `wind 4.9 m/s SE`); the text description is used only as a fallback when
  wind data is absent.
- Timeline: initial fetch is triggered by the network `Connected` event (via
  `WifiBoard::AddNetworkEventCallback`, registered in the board constructor
  before `StartNetwork()`; `SetNetworkEventCallback` remains the primary
  Application callback). The task waits for server time sync (HTTPS
  certificate validation) if the clock is still at 1970, then refreshes every
  15 minutes. HTTP timeout is 10 s; failures are retried with exponential delay
  60 s -> 2 min -> 5 min (max). Disconnect marks cached data stale; reconnect
  triggers an immediate refresh.
- The last successful result is stored in NVS namespace `weather`
  (`temp`, `feel`, `tmin`, `tmax`, `wind` in 0.1 m/s, `wdir`, `code`,
  `updated`) and loaded at boot, so the idle widget shows the cache until the
  first fresh fetch. With no cache, the widget shows `--°C` / `loading...`, or
  `weather offline` after a failed fetch / disconnect; stale cached values
  show `offline` in the details row.
- `Es3c28pDisplay` adds a rounded card below the top bar (y=74, 296x92 px) with
  condition icon, current temperature, wind speed/direction, feels-like and
  daily min/max. It is visible only in `kDeviceStateIdle`, and is hidden in
  listening / speaking / notifying / wifi_configuring / upgrading, when chat
  bubbles are present (alerts/errors), when the volume panel is open and when
  the low-battery popup is visible. `UpdateStatusBar()`, `SetStatus()`,
  `ShowNotification()`, `SetChatMessage()`, `ClearChatMessages()` and the
  volume-panel toggle refresh its visibility immediately; it never overlaps
  the top bar (clock, Wi-Fi, CPU temperature, battery or volume button).
- Verified on hardware (temporary diagnostic builds, then removed): first fetch
  matched Open-Meteo (`3°C`, feels `-2°C`, code 3, min `2°` max `4°`; later
  with wind: `wind 4.9 m/s SE (143°)` vs API 4.90 m/s / 143°); periodic refresh with a shortened 15 s
  interval produced repeated updates; NVS cache was loaded on the next boot
  (`valid=1 temp=3`); an invalid URL produced `HTTP 400` and retries after
  10/20/30 s while telemetry and the rest of UI stayed responsive; simulated
  disconnect/reconnect logged `Network disconnected, marking cached weather
  stale` and refreshed after reconnect; weather task stack high-water was about
  4.6-4.7 KB free of 8 KB and free SRAM stayed stable (~123-126 KB) across
  updates. The final build restores the 15 min interval and 60 s retry.
  The widget layout on the idle screen and hiding during dialogs were confirmed
  visually by the user.

## Startup update check and SD event log

The startup request to `https://api.tenclass.net/xiaozhi/ota/` is kept: it
supplies the MQTT/WebSocket configuration, server time and activation state in
addition to the `firmware` section. Automatic firmware installation is disabled
in `Application::CheckNewVersion()`: when the server advertises a newer version
(or `force: 1`), the firmware is **not** downloaded and no OTA partition is
touched; only a warning is logged
(`New firmware available: <ver> (current <cur>); automatic upgrade disabled,
download skipped`). Firmware is installed manually via USB. The explicit MCP
tool `self.upgrade_firmware` (manual URL, user-requested) is left unchanged.

Important events are appended to `/sdcard/xiaozhi_events.log` when the SD card
is mounted at startup and has at least `EVENT_LOG_MIN_FREE_BYTES` (128 KiB)
free. Each line is timestamped (server local time, or `t+<seconds>` before
server time is known), for example:

```
2026-12-21 13:29:36 System started: firmware 2.6.0, reset USB peripheral
2026-12-21 13:29:41 New firmware available: 2.6.99-test (current 2.6.0, auto-upgrade disabled) [key:firmware:2.6.99-test]
```

Events with a non-empty key are written at most once: the board scans the log
for the `[key:<key>]` marker and skips duplicates. The "new firmware available"
event is keyed by firmware version (`firmware:<version>`), so the same version
is recorded once across boots, while a later version adds one new line. When
the log reaches `EVENT_LOG_MAX_BYTES` (64 KiB) it is rotated to
`/sdcard/xiaozhi_events.old.log`. `Board::LogEvent(key, message)` is the generic
hook; boards without storage use the no-op default.

Verified on hardware with a temporary test build: a simulated server version
`2.6.99-test` produced the warning and event line with no
`Starting firmware upgrade` / download logs; rebooting showed
`Event log: 'firmware:2.6.99-test' already recorded` and the file still had
exactly one line for that version; keyed dedupe was also confirmed with a
duplicate test key; a card without enough free space or absent card is skipped
safely. The test entries were removed from the card by a temporary cleanup
build, and the final stock build was re-flashed and verified stable.

## RGB LED voice control (Stage 6)

`Es3c28pLed` (WS2812 on IO42) keeps its automatic state indication (blue
connecting/starting, red listening, green speaking/notifying, blinking while
activating/upgrading, off in idle at `LED_BRIGHTNESS_PERCENT` = 90%) and adds a
manual override for voice/MCP control:

- `self.led.set_color` (`red`, `green`, `blue`: 0-255 integers) — solid manual
  color;
- `self.led.set_brightness` (`brightness`: 0-100 percent) — scales the manual
  color (uses the last manual color, white by default). This controls the RGB
  status LED/diode, not the LCD backlight (`self.screen.set_brightness`); use
  voice wording like «яркость подсветки» / «яркость диода» for the LED, and
  «яркость 20» stays a screen-brightness request;
- `self.led.turn_off` — turns the LED off in manual mode;
- `self.led.set_auto` — returns to automatic state indication immediately;
- `self.led.status` — reports mode (`auto`/`manual`), `manual_on`, stored
  manual `red`/`green`/`blue` and `brightness`.

Manual mode lasts for the rest of the dialog and while the device is idle, so
a color requested by voice stays visible after the reply ends. The automatic
return to `listening` after `speaking` (follow-up listening) does not reset it.
Leaving `idle` to start a new dialog or entering a system state (`starting`,
`wifi_configuring`, `activating`, `upgrading`, `audio_testing`) resets manual
mode and restores the standard state colors. Same-state refreshes (e.g. VAD
changes) never overwrite the manual color. Manual color/brightness
are stored in RAM only and are lost on reboot (the LED starts in automatic
mode); brightness defaults to the automatic 90% and clipping/range validation
is handled by the MCP property schema (0-255 / 0-100). All LED updates are
mutex-protected; the blink timer is cancelled on manual commands and guarded
by an active flag so a late timer callback cannot override the manual color.

## News headlines (`News.GetHeadlines`, additional)

The current Xiaozhi v2.6.0 codebase has no legacy `main/iot`/`ThingManager`
framework (removed in v1.8.0), so the news "Thing" is exposed through the
board's MCP tool with the requested name `News.GetHeadlines` and the Russian
LLM description («Получить свежие заголовки новостей Санкт-Петербурга с
Fontanka.ru...»).

- `NewsService` (`news_service.h/.cc`) runs a dedicated FreeRTOS task `news`
  (6144-byte stack, priority 2). HTTPS requests (`CreateHttp`, connection id 5,
  timeout 8 s, system CA bundle via the network stack) go to
  `https://<server>/ainews.php`; the application event loop and the tool
  callback never wait on the network.
- The server tracks delivered news per client, so service polls use
  `https://<server>/ainews.php?test=1` (test mode does not consume unread news).
  The worker polls in test mode on `NetworkEvent::Connected`, every 5 minutes,
  and retries failures with backoff 30 s → 2 min → 5 min, waiting for system
  time sync before the first HTTPS request.
- `News.GetHeadlines` is registered with `McpServer::AddAsyncTool`: the MCP
  callback queues a real request **without `test`** to the worker and returns;
  the worker performs the GET, parses the response and completes the tool
  asynchronously. The completion is marshalled back to the main task by
  `McpServer` before the JSON-RPC result is sent, so an 8 s HTTP timeout never
  blocks the event loop.
- JSON is parsed with `cJSON`: `headlines` (array of strings, first 5 are kept)
  and `has_new` (bool). UART logs show the request (`News request (user|test):
  GET ...`), HTTP 200 response (size and first 512 bytes), parsed headlines and
  updates.
- The tool returns headlines from the real user request: first 5 headlines
  separated by `\n` when `has_new` is true, «Новых новостей нет» when `has_new`
  is false, and «Не удалось получить новости» when offline, the fetch failed,
  or the response was invalid/missing fields.
- Memory with the news task: ~95.3 KB free internal SRAM in idle (95 351 B;
  ~102.6 KB before news), ~91.6–92.0 KB during a news dialog, startup watermark
  unchanged at 33 468 B, largest contiguous block after AFE ~48 KB;
  `xiaozhi.bin` is 0x33ddc0 bytes with 0xb2240 bytes (18%) free in the app
  partition.

## Known limitations and hardware notes

- Wi-Fi provisioning uses the stock hotspot portal: with no saved network the
  board starts an open AP (`Xiaozhi-<softAP MAC>`; observed `Xiaozhi-644D`,
  while the station hostname is `Xiaozhi-644C`) and serves the config page at
  `http://192.168.4.1`. Verified: first boot without saved credentials shows
  the portal alert, phone selects a network, credentials are saved to NVS and
  the board connects; after reboot it reconnects automatically without
  starting the AP. If a phone shows an old cached portal page (404 on
  `/reboot`, `Failed to fetch`), open it in a private window or clear cache.
  ESP32-S3 supports 2.4 GHz Wi-Fi only; network selection on the LCD is not
  implemented (optional Stage 8).

- Touch is polled from the LVGL task (`int_gpio_num = GPIO_NUM_NC`) and uses
  `x_max=240`, `y_max=320` with `swap_xy` + `mirror_y` to map the FT6336G's
  portrait coordinates to the 320x240 landscape display.
- Single tap toggles chat from anywhere on the screen except the on-screen
  controls (player/volume buttons and panels, identified by the LVGL object
  that received the press); double tap toggles the backlight without
  persisting a zero brightness (see Stage 3 above).
- Battery: the ADC divider is 200k/200k (multiplier 2.0) and the value is
  treated as reliable within ~10% tolerance (multimeter comparison was skipped
  by decision). CHRG/STDBY is not wired to a GPIO, so charging indication can
  be optimistic when the battery is disconnected and USB is connected.
- Startup network requests: `https://api.tenclass.net/xiaozhi/ota/` is still
  requested because MQTT/WebSocket config, server time and activation come from
  it; automatic firmware download/install is disabled (see above). Temporary
  server/network failures may show the alert `Check for new version failed,
  will retry in 10 seconds`, after which the retry normally succeeds.
- microSD mount is non-fatal; a missing or invalid card does not stop boot.
  It starts at the SDMMC probing frequency; high speed is for later validation.
  Verified: 4-bit mount, root directory listing, reading the existing MP3
  (9,348,797 bytes, valid ID3 header) and write/read/remove of a test file.
  Boot without a card is verified: mount fails with `ESP_ERR_TIMEOUT`, warnings
  are logged and the board still reaches `idle`. Hot reinsertion is
  implemented: a background task checks a mounted card every 5 s
  (`SDCARD_REMOUNT_INTERVAL_MS`) and unmounts it when it disappears, or retries
  mounting while no card is present. Repeated failed probes are quiet; only the
  first miss is logged at warning level. Verified: insert while running ->
  `SD card auto-mounted`, remove -> `SD card removed`, reinsert -> mounted
  again, without reboot or panic. The player stops and waits for its file to
  close before unmount, and SD access is guarded by a recursive mutex; SD state
  is shown in the player panel. Physical card extraction during playback and
  wake-word/voice interruption of real user folders were not exercised with
  actual user media on the card.
- RGB LED is driven by the board-local `Es3c28pLed` (WS2812 on IO42) at
  90% default brightness (`LED_BRIGHTNESS_PERCENT`): blue for boot/connecting,
  red for listening, green for speaking/notifications, blinking while
  activating/upgrading, off in idle. Verified visually on hardware. Manual
  color/brightness control via voice/MCP is implemented in Stage 6 (RAM only,
  lost on reboot; resets when a new dialog starts from idle or in system
  states).
- News (`News.GetHeadlines`) is implemented as an asynchronous MCP tool because
  this codebase has no legacy Thing/IoT framework. Service polls use `?test=1`
  so they do not consume unread news; a user request performs a real GET
  without `test`. Error branches (offline/HTTP error/`has_new=false`) are
  implemented but were not all reproduced on hardware; `has_new` currently
  requires at least one unread headline from the service.
- Known benign warnings in logs: `Emoji not found: robot_2` (missing asset
  emoji), the periodic `SD_HOST: src_freq_hz: 160000000` line while probing
  without a card, and occasional MQTT UDP packet sequence warnings during
  playback.
- Memory budget (final build): ~95.3 KB free internal SRAM at idle, ~91.6–92.0
  KB during voice/news dialog, startup watermark 33 468 B; app partition has
  ~712 KiB free (18%) and assets ~6.3 MiB free. NVS stores only persistent
  user settings (display brightness, audio volume, weather cache, Wi-Fi/server
  configuration); LED manual state is not persisted.
