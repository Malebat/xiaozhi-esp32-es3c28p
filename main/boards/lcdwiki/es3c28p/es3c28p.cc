#include "adc_battery_monitor.h"
#include "application.h"
#include "backlight.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "display/lcd_display.h"
#include "es3c28p_display.h"
#include "es3c28p_led.h"
#include "mcp_server.h"
#include "news_service.h"
#include "sd_audio_player.h"
#include "sd_card.h"
#include "weather_service.h"
#include "wifi_board.h"

#include <cJSON.h>

#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <driver/temperature_sensor.h>
#include <esp_app_desc.h>
#include <esp_lcd_ili9341.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <wifi_station.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "Es3c28pBoard"

// ILI9341 vendor init sequence (matches Quandong ESP32-S3 SPI 2.8 reference)
static const ili9341_lcd_init_cmd_t vendor_specific_init[] = {
    {0xCF, (uint8_t[]){0x00, 0xC1, 0x30}, 3, 0},
    {0xED, (uint8_t[]){0x64, 0x03, 0x12, 0x81}, 4, 0},
    {0xE8, (uint8_t[]){0x85, 0x00, 0x78}, 3, 0},
    {0xCB, (uint8_t[]){0x39, 0x2C, 0x00, 0x34, 0x02}, 5, 0},
    {0xF7, (uint8_t[]){0x20}, 1, 0},
    {0xEA, (uint8_t[]){0x00, 0x00}, 2, 0},
    {0xC0, (uint8_t[]){0x13}, 1, 0},
    {0xC1, (uint8_t[]){0x13}, 1, 0},
    {0xC5, (uint8_t[]){0x22, 0x35}, 2, 0},
    {0xC7, (uint8_t[]){0xBD}, 1, 0},
    {0, (uint8_t[]){0}, 0x11, 0},
    {0x36, (uint8_t[]){0x08}, 1, 0},
    {0xB6, (uint8_t[]){0x0A, 0xA2}, 2, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0xF6, (uint8_t[]){0x01, 0x30}, 2, 0},
    {0xB1, (uint8_t[]){0x00, 0x1B}, 2, 0},
    {0xF2, (uint8_t[]){0x00}, 1, 0},
    {0x26, (uint8_t[]){0x01}, 1, 0},
    {0xE0,
     (uint8_t[]){0x0F, 0x35, 0x31, 0x0B, 0x0E, 0x06, 0x49, 0xA7, 0x33, 0x07, 0x0F, 0x03, 0x0C, 0x0A,
                 0x00},
     15, 0},
    {0xE1,
     (uint8_t[]){0x00, 0x0A, 0x0F, 0x04, 0x11, 0x08, 0x36, 0x58, 0x4D, 0x07, 0x10, 0x0C, 0x32, 0x34,
                 0x0F},
     15, 0},
    {0, (uint8_t[]){0}, 0x11, 0},
    {0, (uint8_t[]){0}, 0x29, 0},
};

class Es3c28pBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t codec_i2c_bus_ = nullptr;
    Button boot_button_;
    Es3c28pDisplay* display_ = nullptr;
    SdCard sd_card_;
    WeatherService weather_service_;
    NewsService news_service_;
    SdAudioPlayer sd_player_;
    AdcBatteryMonitor adc_battery_monitor_;
    temperature_sensor_handle_t temp_sensor_ = nullptr;

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags =
                {
                    .enable_internal_pullup = 1,
                },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_SPI_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SPI_SCK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    // Board audio amplifier enable pin, active low
    void InitializeAudioPaEnable() {
        gpio_config_t io_conf = {};
        io_conf.pin_bit_mask = (1ULL << AUDIO_PA_ENABLE_PIN);
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
        io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_conf.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io_conf);
        gpio_set_level(AUDIO_PA_ENABLE_PIN, 0);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

    void InitializeIli9341Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;

        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_SPI_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        ESP_LOGD(TAG, "Install LCD driver");
        const ili9341_vendor_config_t vendor_config = {
            .init_cmds = &vendor_specific_init[0],
            .init_cmds_size = sizeof(vendor_specific_init) / sizeof(ili9341_lcd_init_cmd_t),
        };

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.flags.reset_active_high = 1;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        panel_config.vendor_config = (void*)&vendor_config;
        ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(panel_io, &panel_config, &panel));

        esp_lcd_panel_reset(panel);
        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);

        display_ = new Es3c28pDisplay(panel_io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                      DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                      DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeTouch() {
        esp_lcd_touch_handle_t tp = nullptr;
        esp_lcd_touch_config_t tp_cfg = {
            // The FT6336G reports raw coordinates in the panel's native
            // portrait 240x320 frame. The axis swap below turns them into
            // landscape 320x240 coordinates.
            .x_max = DISPLAY_HEIGHT,
            .y_max = DISPLAY_WIDTH,
            .rst_gpio_num = TOUCH_RST_PIN,
            // Poll the controller from the LVGL task. The interrupt line is
            // not reliable enough on this panel to gate all reads on it.
            .int_gpio_num = GPIO_NUM_NC,
            .levels =
                {
                    .reset = 0,
                    .interrupt = 0,
                },
            .flags =
                {
                    .swap_xy = DISPLAY_SWAP_XY ? 1U : 0U,
                    .mirror_x = DISPLAY_MIRROR_X ? 1U : 0U,
                    .mirror_y = DISPLAY_MIRROR_Y ? 1U : 0U,
                },
        };
        esp_lcd_panel_io_handle_t tp_io_handle = nullptr;
        esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
        tp_io_config.scl_speed_hz = 400 * 1000;
        esp_err_t ret = esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_config, &tp_io_handle);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to create touch IO: %s (touch disabled)", esp_err_to_name(ret));
            return;
        }
        ESP_LOGI(TAG, "Initialize touch controller FT6336G");
        ret = esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, &tp);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to init FT6336G touch: %s (touch disabled)",
                     esp_err_to_name(ret));
            return;
        }

        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(),
            .handle = tp,
        };
        lvgl_port_add_touch(&touch_cfg);
        ESP_LOGI(TAG, "Touch controller initialized");
    }

    void InitializeTemperatureSensor() {
        temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(
            TEMPERATURE_SENSOR_RANGE_MIN_C, TEMPERATURE_SENSOR_RANGE_MAX_C);
        esp_err_t ret = temperature_sensor_install(&config, &temp_sensor_);
        if (ret != ESP_OK) {
            temp_sensor_ = nullptr;
            ESP_LOGW(TAG, "Temperature sensor not available: %s", esp_err_to_name(ret));
            return;
        }
        ret = temperature_sensor_enable(temp_sensor_);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to enable temperature sensor: %s", esp_err_to_name(ret));
            temperature_sensor_uninstall(temp_sensor_);
            temp_sensor_ = nullptr;
            return;
        }
        ESP_LOGI(TAG, "Temperature sensor initialized");
    }

    void InitializeSdCard() {
        esp_err_t ret = sd_card_.Mount(SDCARD_MOUNT_POINT);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "SD card not available at boot: %s", esp_err_to_name(ret));
        }
        BaseType_t ok = xTaskCreate(
            [](void* arg) {
                auto* board = static_cast<Es3c28pBoard*>(arg);
                while (true) {
                    vTaskDelay(pdMS_TO_TICKS(SDCARD_REMOUNT_INTERVAL_MS));
                    if (board->sd_card_.IsMounted()) {
                        if (!board->sd_card_.CheckPresent()) {
                            ESP_LOGW(TAG, "SD card removed");
                            board->sd_player_.NotifyCardRemoved();
                            for (int i = 0; i < 50 && board->sd_player_.IsBusy(); ++i) {
                                vTaskDelay(pdMS_TO_TICKS(10));
                            }
                            board->sd_card_.Unmount();
                        }
                    } else {
                        esp_err_t mount_ret = board->sd_card_.Mount(SDCARD_MOUNT_POINT);
                        if (mount_ret == ESP_OK) {
                            ESP_LOGI(TAG, "SD card auto-mounted");
                            board->sd_player_.NotifyCardInserted();
                        }
                    }
                }
            },
            "sd_remount", 6144, this, 2, nullptr);
        if (ok != pdPASS) {
            ESP_LOGW(TAG, "Failed to start SD remount task");
        }
    }

public:
    Es3c28pBoard()
        : boot_button_(BOOT_BUTTON_GPIO),
          sd_card_(SDCARD_CLK_PIN, SDCARD_CMD_PIN, SDCARD_D0_PIN, SDCARD_D1_PIN, SDCARD_D2_PIN,
                   SDCARD_D3_PIN),
          sd_player_(sd_card_, Application::GetInstance().GetAudioService()),
          adc_battery_monitor_(BATTERY_ADC_UNIT, BATTERY_ADC_CHANNEL, BATTERY_UPPER_RESISTOR,
                               BATTERY_LOWER_RESISTOR) {
        InitializeI2c();
        InitializeAudioPaEnable();
        InitializeSpi();
        InitializeIli9341Display();
        InitializeTouch();
        InitializeTemperatureSensor();
        InitializeSdCard();

        char boot_message[128];
        const esp_app_desc_t* app_desc = esp_app_get_description();
        snprintf(boot_message, sizeof(boot_message), "System started: firmware %s, reset %s",
                 app_desc != nullptr ? app_desc->version : "unknown",
                 Board::ResetReasonName(esp_reset_reason()));
        LogEvent("", boot_message);

        InitializeButtons();
        GetBacklight()->RestoreBrightness();

        // Register before Application::StartNetwork() so the first Connected
        // event triggers the initial weather fetch and news fetch. Application
        // later sets its own primary callback; WifiBoard keeps both.
        news_service_.Start();
        AddNetworkEventCallback([this](NetworkEvent event, const std::string&) {
            if (event == NetworkEvent::Connected) {
                weather_service_.OnNetworkConnected();
                news_service_.OnNetworkConnected();
            } else if (event == NetworkEvent::Disconnected) {
                weather_service_.OnNetworkDisconnected();
                news_service_.OnNetworkDisconnected();
            }
        });
        weather_service_.Start([this](const WeatherInfo& info) {
            Application::GetInstance().Schedule([this, info]() {
                if (display_ != nullptr) {
                    display_->SetWeatherInfo(info);
                }
            });
        });

        InitializePlayer();
        InitializeTools();
    }

    void InitializePlayer() {
        sd_player_.SetTracksCallback([this](const std::vector<std::string>& tracks) {
            Application::GetInstance().Schedule([this, tracks]() {
                if (display_ != nullptr) {
                    display_->SetPlayerTracks(tracks);
                }
            });
        });
        sd_player_.SetStatusCallback([this](const SdPlayerStatus& status) {
            PlayerUiStatus ui;
            ui.playing = status.state == SdPlayerStatus::State::Playing ||
                         status.state == SdPlayerStatus::State::Paused;
            ui.paused = status.state == SdPlayerStatus::State::Paused;
            ui.error = status.state == SdPlayerStatus::State::Error;
            ui.track = status.current_file;
            ui.message = status.error;
            ui.mode_label = SdAudioPlayer::ModeLabel(status.mode);
            ui.position_ms = status.position_ms;
            ui.duration_ms = status.duration_ms;
            Application::GetInstance().Schedule([this, ui]() {
                if (display_ != nullptr) {
                    display_->SetPlayerStatus(ui);
                }
            });
        });
        sd_player_.Start();
        Application::GetInstance().GetAudioService().SetLocalSourceInterruptCallback(
            [this]() { sd_player_.NotifyAudioInterrupted(); });

        if (display_ != nullptr) {
            display_->SetPlayerCallbacks(
                [this]() { sd_player_.PostTogglePause(); }, [this]() { sd_player_.PostStop(); },
                [this]() { sd_player_.PostNext(); }, [this]() { sd_player_.PostCycleMode(); },
                [this]() { sd_player_.PostRefresh(); },
                [this](const std::string& path) { sd_player_.PostPlay(path); });
        }
    }

    std::string PlayerStatusJson() {
        SdPlayerStatus status = sd_player_.GetStatus();
        auto tracks = sd_player_.GetTracks();
        const char* state = "stopped";
        switch (status.state) {
            case SdPlayerStatus::State::Playing:
                state = "playing";
                break;
            case SdPlayerStatus::State::Paused:
                state = "paused";
                break;
            case SdPlayerStatus::State::Error:
                state = "error";
                break;
            default:
                state = "stopped";
                break;
        }

        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "state", state);
        cJSON_AddStringToObject(root, "mode", SdAudioPlayer::ModeName(status.mode));
        cJSON_AddStringToObject(root, "current_file",
                                SdAudioPlayer::RelativeName(status.current_file).c_str());
        cJSON_AddNumberToObject(root, "current_index", status.current_index);
        cJSON_AddNumberToObject(root, "track_count", status.track_count);
        cJSON_AddNumberToObject(root, "position_ms", status.position_ms);
        cJSON_AddNumberToObject(root, "duration_ms", status.duration_ms);
        cJSON_AddStringToObject(root, "error", status.error.c_str());
        cJSON* list = cJSON_CreateArray();
        for (const auto& track : tracks) {
            cJSON_AddItemToArray(list,
                                 cJSON_CreateString(SdAudioPlayer::RelativeName(track).c_str()));
        }
        cJSON_AddItemToObject(root, "files", list);
        cJSON* folders = cJSON_CreateArray();
        for (const auto& dir : sd_card_.ListDirs(SDCARD_MOUNT_POINT, 64)) {
            cJSON_AddItemToArray(folders,
                                 cJSON_CreateString(SdAudioPlayer::RelativeName(dir).c_str()));
        }
        cJSON_AddItemToObject(root, "folders", folders);
        char* printed = cJSON_PrintUnformatted(root);
        std::string result(printed != nullptr ? printed : "{}");
        cJSON_free(printed);
        cJSON_Delete(root);
        return result;
    }

    std::string LedStatusJson(Led* led) {
        Es3c28pLed::State state = static_cast<Es3c28pLed*>(led)->GetState();
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "mode", state.manual ? "manual" : "auto");
        cJSON_AddBoolToObject(root, "manual_on", state.manual_on);
        cJSON_AddNumberToObject(root, "red", state.red);
        cJSON_AddNumberToObject(root, "green", state.green);
        cJSON_AddNumberToObject(root, "blue", state.blue);
        cJSON_AddNumberToObject(root, "brightness", state.brightness);
        char* printed = cJSON_PrintUnformatted(root);
        std::string result(printed != nullptr ? printed : "{}");
        cJSON_free(printed);
        cJSON_Delete(root);
        return result;
    }

    void InitializeTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool(
            "self.sd.list_files",
            "List audio files (WAV/MP3) and folders on the device's microSD card (folders up to "
            "2 levels deep) and return the current player state. File names are relative paths "
            "like `Rock/song.mp3`.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue { return PlayerStatusJson(); });
        mcp.AddTool(
            "self.sd.play",
            "Play an audio file from the microSD card through the speaker. Only works while the "
            "device is idle. `file` is a file name or relative path from self.sd.list_files (for "
            "example `scream_in_life.mp3` or `Rock/song.mp3`); if omitted, plays the last/first "
            "audio file.",
            PropertyList({Property("file", kPropertyTypeString, "")}),
            [this](const PropertyList& properties) -> ReturnValue {
                sd_player_.PostPlay(properties["file"].value<std::string>());
                return true;
            });
        mcp.AddTool("self.sd.pause", "Pause microSD audio playback.", PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        sd_player_.PostPause();
                        return true;
                    });
        mcp.AddTool("self.sd.resume", "Resume paused microSD audio playback.", PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        sd_player_.PostResume();
                        return true;
                    });
        mcp.AddTool("self.sd.stop", "Stop microSD audio playback.", PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        sd_player_.PostStop();
                        return true;
                    });
        mcp.AddTool("self.sd.next", "Skip to the next audio file on the microSD card.",
                    PropertyList(), [this](const PropertyList&) -> ReturnValue {
                        sd_player_.PostNext();
                        return true;
                    });
        mcp.AddTool("self.sd.status", "Get microSD audio player status and progress.",
                    PropertyList(),
                    [this](const PropertyList&) -> ReturnValue { return PlayerStatusJson(); });
        mcp.AddTool(
            "self.sd.set_mode",
            "Set microSD playback mode: `single` (stop after the current file), `sequential` "
            "(play all files in the folder in alphabetical order), or `random` (play random "
            "files from all audio files on the SD card).",
            PropertyList({Property("mode", kPropertyTypeString)}),
            [this](const PropertyList& properties) -> ToolResult {
                std::string mode = properties["mode"].value<std::string>();
                if (mode == "single") {
                    sd_player_.PostSetMode(SdPlaybackMode::Single);
                } else if (mode == "sequential" || mode == "all") {
                    sd_player_.PostSetMode(SdPlaybackMode::Sequential);
                } else if (mode == "random" || mode == "shuffle") {
                    sd_player_.PostSetMode(SdPlaybackMode::Random);
                } else {
                    return std::unexpected(
                        std::string("mode must be single, sequential or random"));
                }
                return true;
            });
        mcp.AddTool(
            "self.sd.play_all",
            "Play all audio files in alphabetical order (sequential mode), including files in "
            "subfolders up to 2 levels deep. If `folder` is given (e.g. `Rock` or `Rock/90s`), "
            "only files inside that folder are played. Starts as soon as the device is idle.",
            PropertyList({Property("folder", kPropertyTypeString, "")}),
            [this](const PropertyList& properties) -> ReturnValue {
                sd_player_.PostPlayAll(properties["folder"].value<std::string>());
                return true;
            });
        mcp.AddTool(
            "self.sd.play_random",
            "Play a random audio file from all audio files on the microSD card (random mode), "
            "including files in subfolders up to 2 levels deep. If `folder` is given, picks a "
            "random file inside that folder. Starts as soon as the device is idle.",
            PropertyList({Property("folder", kPropertyTypeString, "")}),
            [this](const PropertyList& properties) -> ReturnValue {
                sd_player_.PostPlayRandom(properties["folder"].value<std::string>());
                return true;
            });

        Led* led = GetLed();
        mcp.AddTool(
            "self.led.set_color",
            "Set the RGB status LED (onboard WS2812 / диод / светодиод, NOT the LCD screen "
            "backlight) of the device to a solid color in manual mode. Use this for voice "
            "requests like «включи красный/зелёный/синий светодиод», «включи свет», «цвет "
            "диода», «RGB color», `red`, `green`, `blue` are 0-255 channel levels. The color "
            "stays in manual mode for the rest of the dialog and while the device is idle "
            "until a new dialog starts from idle, `self.led.set_auto` is called, or the device "
            "reboots.",
            PropertyList({Property("red", kPropertyTypeInteger, 0, 255),
                          Property("green", kPropertyTypeInteger, 0, 255),
                          Property("blue", kPropertyTypeInteger, 0, 255)}),
            [led](const PropertyList& properties) -> ReturnValue {
                uint8_t r = static_cast<uint8_t>(properties["red"].value<int>());
                uint8_t g = static_cast<uint8_t>(properties["green"].value<int>());
                uint8_t b = static_cast<uint8_t>(properties["blue"].value<int>());
                static_cast<Es3c28pLed*>(led)->SetColor(r, g, b);
                return true;
            });
        mcp.AddTool("self.led.set_brightness",
                    "Set the brightness of the RGB status LED / indicator diode in manual mode "
                    "(0-100 percent). Use for «яркость подсветки», «яркость диода», «яркость "
                    "светодиода», «яркость RGB», «LED brightness». This is the RGB status LED, "
                    "NOT the LCD/display backlight; do not use this tool for screen brightness "
                    "(`self.screen.set_brightness`). Uses the last manual color (white by "
                    "default). The manual state lasts for the rest of the dialog and while idle "
                    "until a new dialog starts from idle, `self.led.set_auto` is called, or it "
                    "reboots.",
                    PropertyList({Property("brightness", kPropertyTypeInteger, 0, 100)}),
                    [led](const PropertyList& properties) -> ReturnValue {
                        uint8_t brightness =
                            static_cast<uint8_t>(properties["brightness"].value<int>());
                        static_cast<Es3c28pLed*>(led)->SetBrightness(brightness);
                        return true;
                    });
        mcp.AddTool("self.led.turn_off",
                    "Turn off the RGB status LED (onboard WS2812 / диод / светодиод, NOT the LCD "
                    "screen) in manual mode. Use for «выключи светодиод», «выключи диод», "
                    "«погаси индикатор», «turn off the LED». The LED stays off for the rest of "
                    "the dialog and while idle until a new color/brightness command, "
                    "`self.led.set_auto`, a new dialog from idle, or a reboot.",
                    PropertyList(), [led](const PropertyList&) -> ReturnValue {
                        static_cast<Es3c28pLed*>(led)->TurnOff();
                        return true;
                    });
        mcp.AddTool(
            "self.led.set_auto",
            "Return the RGB status LED (onboard WS2812 / диод / светодиод) to automatic mode: "
            "it shows the standard device state colors (blue connecting, red listening, green "
            "speaking, off in idle). Use for requests like «верни обычный режим», «верни "
            "автоматическую подсветку».",
            PropertyList(), [led](const PropertyList&) -> ReturnValue {
                static_cast<Es3c28pLed*>(led)->SetAutoMode();
                return true;
            });
        mcp.AddTool("self.led.status",
                    "Get the RGB status LED mode (auto/manual), stored manual color, brightness "
                    "and whether the manual LED is on.",
                    PropertyList(),
                    [this, led](const PropertyList&) -> ReturnValue { return LedStatusJson(led); });

        mcp.AddAsyncTool(
            "News.GetHeadlines",
            "Получить свежие заголовки новостей Санкт-Петербурга с Fontanka.ru. Используй, когда "
            "пользователь спрашивает \"Что нового?\", \"Какие новости?\", \"Расскажи новости\".",
            PropertyList(), [this](const PropertyList&, ToolCompletion completion) {
                news_service_.RequestHeadlines(
                    [completion = std::move(completion)](std::string text) {
                        completion(ToolResult(std::move(text)));
                    });
            });
        ESP_LOGI(TAG, "Thing registered: News.GetHeadlines");
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN, GPIO_NUM_NC, AUDIO_CODEC_ES8311_ADDR, true, true);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return display_; }

    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual Led* GetLed() override {
        static Es3c28pLed led(BUILTIN_LED_GPIO, LED_BRIGHTNESS_PERCENT);
        return &led;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        charging = adc_battery_monitor_.IsCharging();
        discharging = adc_battery_monitor_.IsDischarging();
        level = adc_battery_monitor_.GetBatteryLevel();
        return true;
    }

    virtual bool GetTemperature(float& esp32temp) override {
        if (temp_sensor_ == nullptr) {
            return false;
        }
        return temperature_sensor_get_celsius(temp_sensor_, &esp32temp) == ESP_OK;
    }

    void LogEvent(const std::string& key, const std::string& message) override {
        std::lock_guard<std::recursive_mutex> sd_lock(sd_card_.Mutex());
        if (!sd_card_.IsMounted()) {
            return;
        }

        uint64_t total_bytes = 0;
        uint64_t free_bytes = 0;
        if (esp_vfs_fat_info(SDCARD_MOUNT_POINT, &total_bytes, &free_bytes) != ESP_OK) {
            ESP_LOGW(TAG, "Event log: cannot read free space on SD card");
            return;
        }
        if (free_bytes < EVENT_LOG_MIN_FREE_BYTES) {
            ESP_LOGW(TAG, "Event log skipped: only %llu bytes free on SD card",
                     static_cast<unsigned long long>(free_bytes));
            return;
        }

        // Deduplicate keyed events by scanning the existing log for their marker.
        char marker[160] = {};
        if (!key.empty()) {
            snprintf(marker, sizeof(marker), "[key:%s]", key.c_str());
            FILE* existing = fopen(EVENT_LOG_PATH, "r");
            if (existing != nullptr) {
                char line[256];
                bool found = false;
                while (fgets(line, sizeof(line), existing) != nullptr) {
                    if (strstr(line, marker) != nullptr) {
                        found = true;
                        break;
                    }
                }
                fclose(existing);
                if (found) {
                    ESP_LOGI(TAG, "Event log: '%s' already recorded", key.c_str());
                    return;
                }
            }
        }

        // Keep the log bounded: rotate the current file once before it exceeds
        // EVENT_LOG_MAX_BYTES, so old events remain available as .old.log.
        struct stat st = {};
        if (stat(EVENT_LOG_PATH, &st) == 0 &&
            static_cast<uint64_t>(st.st_size) >= EVENT_LOG_MAX_BYTES) {
            remove(EVENT_LOG_OLD_PATH);
            if (rename(EVENT_LOG_PATH, EVENT_LOG_OLD_PATH) != 0) {
                ESP_LOGW(TAG, "Event log: failed to rotate %s", EVENT_LOG_PATH);
            }
        }

        FILE* file = fopen(EVENT_LOG_PATH, "a");
        if (file == nullptr) {
            ESP_LOGW(TAG, "Event log: failed to open %s", EVENT_LOG_PATH);
            return;
        }

        char timestamp[32];
        time_t now = time(nullptr);
        struct tm local_time = {};
        localtime_r(&now, &local_time);
        if (local_time.tm_year + 1900 >= 2024) {
            strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &local_time);
        } else {
            // Server time is not set yet (early boot): record uptime instead.
            snprintf(timestamp, sizeof(timestamp), "t+%llds",
                     static_cast<long long>(esp_timer_get_time() / 1000000));
        }

        if (marker[0] != '\0') {
            fprintf(file, "%s %s %s\n", timestamp, message.c_str(), marker);
        } else {
            fprintf(file, "%s %s\n", timestamp, message.c_str());
        }
        fflush(file);
        fclose(file);

        ESP_LOGI(TAG, "Event log: %s", message.c_str());
    }
};

DECLARE_BOARD(Es3c28pBoard);
