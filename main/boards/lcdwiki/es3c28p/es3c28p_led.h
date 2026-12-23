#ifndef ES3C28P_LED_H
#define ES3C28P_LED_H

#include "led/led.h"

#include <driver/gpio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <led_strip.h>

#include <mutex>

// WS2812 status LED for the ES3C28P board. Unlike SingleLed, which uses very low
// fixed channel values, every color is emitted at the configured brightness
// (LED_BRIGHTNESS_PERCENT, 90% by default).
class Es3c28pLed : public Led {
public:
    Es3c28pLed(gpio_num_t gpio, uint8_t brightness_percent);
    ~Es3c28pLed() override;

    void OnStateChanged() override;

private:
    static constexpr int kBlinkInfinite = -1;

    gpio_num_t gpio_;
    uint8_t brightness_percent_;
    led_strip_handle_t led_strip_ = nullptr;
    esp_timer_handle_t blink_timer_ = nullptr;
    std::mutex mutex_;
    uint8_t r_ = 0, g_ = 0, b_ = 0;
    int blink_counter_ = 0;
    int blink_interval_ms_ = 0;

    void SetColor(uint8_t r, uint8_t g, uint8_t b);
    void TurnOn();
    void TurnOff();
    void StartBlinkTask(int times, int interval_ms);
    void OnBlinkTimer();
    void WriteColorLocked();
    void ClearLocked();
};

#endif  // ES3C28P_LED_H
