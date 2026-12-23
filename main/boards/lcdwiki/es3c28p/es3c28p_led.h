#ifndef ES3C28P_LED_H
#define ES3C28P_LED_H

#include "led/led.h"

#include <driver/gpio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <led_strip.h>

#include <cstdint>
#include <mutex>

// WS2812 status LED for the ES3C28P board. Unlike SingleLed, which uses very low
// fixed channel values, every color is emitted at the configured brightness
// (LED_BRIGHTNESS_PERCENT, 90% by default).
//
// Besides the automatic state indication, the LED supports a manual override
// (voice / MCP). Manual mode is kept for the rest of the dialog (speaking,
// follow-up listening, idle) so a requested color stays visible until the user
// returns to idle. Leaving idle to start a new dialog, a system state
// (starting, Wi-Fi config, activating, upgrading, audio testing), SetAutoMode()
// or a reboot resets manual mode and restores the standard state colors.
// Manual color/brightness are not persisted to NVS.
class Es3c28pLed : public Led {
public:
    struct State {
        bool manual = false;
        bool manual_on = false;
        uint8_t red = 255;
        uint8_t green = 255;
        uint8_t blue = 255;
        uint8_t brightness = 100;
    };

    Es3c28pLed(gpio_num_t gpio, uint8_t brightness_percent);
    ~Es3c28pLed() override;

    void OnStateChanged() override;

    // Manual control. red/green/blue are 0-255 channel levels, brightness is
    // 0-100 percent. Manual state is in-memory only and is lost on reboot.
    void SetColor(uint8_t r, uint8_t g, uint8_t b);
    void SetBrightness(uint8_t percent);
    void TurnOff();
    void SetAutoMode();
    State GetState();

private:
    static constexpr int kBlinkInfinite = -1;

    gpio_num_t gpio_;
    uint8_t auto_brightness_percent_;
    uint8_t manual_brightness_percent_;
    uint8_t manual_r_ = 255;
    uint8_t manual_g_ = 255;
    uint8_t manual_b_ = 255;
    bool manual_mode_ = false;
    bool manual_on_ = false;
    int last_state_ = -1;

    led_strip_handle_t led_strip_ = nullptr;
    esp_timer_handle_t blink_timer_ = nullptr;
    std::mutex mutex_;
    uint8_t r_ = 0, g_ = 0, b_ = 0;
    uint8_t active_brightness_percent_ = 0;
    bool blink_active_ = false;
    int blink_counter_ = 0;
    int blink_interval_ms_ = 0;

    void SetAutoColorLocked(uint8_t r, uint8_t g, uint8_t b);
    void TurnOnLocked();
    void TurnOffLocked();
    void StartBlinkTaskLocked(int times, int interval_ms);
    void StopBlinkLocked();
    void OnBlinkTimer();
    void ApplyAutoStateLocked(int device_state);
    void WriteColorLocked();
    void ClearLocked();
};

#endif  // ES3C28P_LED_H
