#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE 24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

#define AUDIO_I2S_GPIO_MCLK GPIO_NUM_4
#define AUDIO_I2S_GPIO_WS GPIO_NUM_7
#define AUDIO_I2S_GPIO_BCLK GPIO_NUM_5
#define AUDIO_I2S_GPIO_DIN GPIO_NUM_6
#define AUDIO_I2S_GPIO_DOUT GPIO_NUM_8

#define AUDIO_CODEC_I2C_SCL_PIN GPIO_NUM_15
#define AUDIO_CODEC_I2C_SDA_PIN GPIO_NUM_16
#define AUDIO_CODEC_ES8311_ADDR ES8311_CODEC_DEFAULT_ADDR

// GPIO1 low enables the onboard audio amplifier
#define AUDIO_PA_ENABLE_PIN GPIO_NUM_1

#define BUILTIN_LED_GPIO GPIO_NUM_42
#define LED_BRIGHTNESS_PERCENT 90
#define BOOT_BUTTON_GPIO GPIO_NUM_0
#define VOLUME_UP_BUTTON_GPIO GPIO_NUM_NC
#define VOLUME_DOWN_BUTTON_GPIO GPIO_NUM_NC

#define DISPLAY_SPI_SCK_PIN GPIO_NUM_12
#define DISPLAY_SPI_MOSI_PIN GPIO_NUM_11
#define DISPLAY_DC_PIN GPIO_NUM_46
#define DISPLAY_SPI_CS_PIN GPIO_NUM_10

// Landscape display (matches Quandong reference orientation)
#define DISPLAY_WIDTH 320
#define DISPLAY_HEIGHT 240
#define DISPLAY_MIRROR_X false
#define DISPLAY_MIRROR_Y true
#define DISPLAY_SWAP_XY true

#define DISPLAY_OFFSET_X 0
#define DISPLAY_OFFSET_Y 0

#define DISPLAY_BACKLIGHT_PIN GPIO_NUM_45
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false

// Touch (FT6336G) on the shared I2C bus
#define TOUCH_I2C_SCL_PIN GPIO_NUM_15
#define TOUCH_I2C_SDA_PIN GPIO_NUM_16
#define TOUCH_RST_PIN GPIO_NUM_18
#define TOUCH_INT_PIN GPIO_NUM_17
#define TOUCH_I2C_ADDR 0x38

// microSD (SDMMC 4-bit)
#define SDCARD_CLK_PIN GPIO_NUM_38
#define SDCARD_CMD_PIN GPIO_NUM_40
#define SDCARD_D0_PIN GPIO_NUM_39
#define SDCARD_D1_PIN GPIO_NUM_41
#define SDCARD_D2_PIN GPIO_NUM_48
#define SDCARD_D3_PIN GPIO_NUM_47
#define SDCARD_MOUNT_POINT "/sdcard"
// Background presence check / auto-remount interval
#define SDCARD_REMOUNT_INTERVAL_MS 5000

// Important-event log kept in the root of the SD card. One line per event;
// events with the same non-empty key are written only once.
#define EVENT_LOG_PATH SDCARD_MOUNT_POINT "/xiaozhi_events.log"
#define EVENT_LOG_OLD_PATH SDCARD_MOUNT_POINT "/xiaozhi_events.old.log"
#define EVENT_LOG_MAX_BYTES (64 * 1024)
#define EVENT_LOG_MIN_FREE_BYTES (128 * 1024)

// Battery ADC: IO9 (ADC1_CH8), 200k/200k divider => multiplier 2.0
#define BATTERY_ADC_CHANNEL ADC_CHANNEL_8
#define BATTERY_ADC_UNIT ADC_UNIT_1
#define BATTERY_UPPER_RESISTOR 200000.0f
#define BATTERY_LOWER_RESISTOR 200000.0f

// Telemetry status bar refresh interval
#define TELEMETRY_UPDATE_INTERVAL_MS 15000

// Internal temperature sensor range (ESP32-S3 die temperature)
#define TEMPERATURE_SENSOR_RANGE_MIN_C 20
#define TEMPERATURE_SENSOR_RANGE_MAX_C 100

#endif  // _BOARD_CONFIG_H_
