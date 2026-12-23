#include "es3c28p_led.h"

#include "application.h"

#include <esp_log.h>

#define TAG "Es3c28pLed"

Es3c28pLed::Es3c28pLed(gpio_num_t gpio, uint8_t brightness_percent)
    : gpio_(gpio),
      auto_brightness_percent_(brightness_percent > 100 ? 100 : brightness_percent),
      manual_brightness_percent_(auto_brightness_percent_),
      active_brightness_percent_(auto_brightness_percent_) {
    if (gpio_ == GPIO_NUM_NC) {
        ESP_LOGW(TAG, "Es3c28pLed initialized with GPIO_NUM_NC, LED disabled");
        return;
    }

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num = gpio_;
    strip_config.max_leds = 1;
    strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    strip_config.led_model = LED_MODEL_WS2812;

    led_strip_rmt_config_t rmt_config = {};
    rmt_config.resolution_hz = 10 * 1000 * 1000;  // 10 MHz

    esp_err_t ret = led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip_);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to create LED strip on GPIO%d: %s (LED disabled)", gpio_,
                 esp_err_to_name(ret));
        led_strip_ = nullptr;
        return;
    }
    led_strip_clear(led_strip_);
    ESP_LOGI(TAG,
             "LED initialized on GPIO%d, default brightness %u%%, manual defaults "
             "R=%u G=%u B=%u at %u%%",
             gpio_, auto_brightness_percent_, manual_r_, manual_g_, manual_b_,
             manual_brightness_percent_);

    esp_timer_create_args_t blink_timer_args = {
        .callback =
            [](void* arg) {
                auto* led = static_cast<Es3c28pLed*>(arg);
                led->OnBlinkTimer();
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "es3c28p_led_blink",
        .skip_unhandled_events = false,
    };
    ESP_ERROR_CHECK(esp_timer_create(&blink_timer_args, &blink_timer_));
}

Es3c28pLed::~Es3c28pLed() {
    if (blink_timer_ != nullptr) {
        esp_timer_stop(blink_timer_);
        esp_timer_delete(blink_timer_);
    }
    if (led_strip_ != nullptr) {
        led_strip_del(led_strip_);
    }
}

void Es3c28pLed::SetAutoColorLocked(uint8_t r, uint8_t g, uint8_t b) {
    r_ = r;
    g_ = g;
    b_ = b;
}

void Es3c28pLed::WriteColorLocked() {
    if (led_strip_ == nullptr) {
        return;
    }
    uint8_t r =
        static_cast<uint8_t>((static_cast<uint32_t>(r_) * active_brightness_percent_) / 100);
    uint8_t g =
        static_cast<uint8_t>((static_cast<uint32_t>(g_) * active_brightness_percent_) / 100);
    uint8_t b =
        static_cast<uint8_t>((static_cast<uint32_t>(b_) * active_brightness_percent_) / 100);
    led_strip_set_pixel(led_strip_, 0, r, g, b);
    led_strip_refresh(led_strip_);
}

void Es3c28pLed::ClearLocked() {
    if (led_strip_ != nullptr) {
        led_strip_clear(led_strip_);
    }
}

void Es3c28pLed::TurnOnLocked() {
    if (led_strip_ == nullptr) {
        return;
    }
    if (blink_timer_ != nullptr) {
        esp_timer_stop(blink_timer_);
    }
    blink_active_ = false;
    WriteColorLocked();
}

void Es3c28pLed::TurnOffLocked() {
    if (led_strip_ == nullptr) {
        return;
    }
    StopBlinkLocked();
    ClearLocked();
}

void Es3c28pLed::StopBlinkLocked() {
    blink_active_ = false;
    if (blink_timer_ != nullptr) {
        esp_timer_stop(blink_timer_);
    }
}

void Es3c28pLed::StartBlinkTaskLocked(int times, int interval_ms) {
    if (led_strip_ == nullptr || blink_timer_ == nullptr) {
        return;
    }
    esp_timer_stop(blink_timer_);
    blink_counter_ = times * 2;
    blink_interval_ms_ = interval_ms;
    blink_active_ = true;
    esp_timer_start_periodic(blink_timer_, interval_ms * 1000);
}

void Es3c28pLed::OnBlinkTimer() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!blink_active_) {
        return;
    }
    blink_counter_--;
    if (blink_counter_ & 1) {
        WriteColorLocked();
    } else {
        ClearLocked();
        if (blink_counter_ == 0) {
            blink_active_ = false;
            esp_timer_stop(blink_timer_);
        }
    }
}

void Es3c28pLed::ApplyAutoStateLocked(int device_state) {
    active_brightness_percent_ = auto_brightness_percent_;
    switch (device_state) {
        case kDeviceStateStarting:
            SetAutoColorLocked(0, 0, 255);
            StartBlinkTaskLocked(kBlinkInfinite, 100);
            break;
        case kDeviceStateWifiConfiguring:
            SetAutoColorLocked(0, 0, 255);
            StartBlinkTaskLocked(kBlinkInfinite, 500);
            break;
        case kDeviceStateIdle:
            TurnOffLocked();
            break;
        case kDeviceStateConnecting:
            SetAutoColorLocked(0, 0, 255);
            TurnOnLocked();
            break;
        case kDeviceStateListening:
        case kDeviceStateAudioTesting:
            SetAutoColorLocked(255, 0, 0);
            TurnOnLocked();
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            SetAutoColorLocked(0, 255, 0);
            TurnOnLocked();
            break;
        case kDeviceStateUpgrading:
            SetAutoColorLocked(0, 255, 0);
            StartBlinkTaskLocked(kBlinkInfinite, 100);
            break;
        case kDeviceStateActivating:
            SetAutoColorLocked(0, 255, 0);
            StartBlinkTaskLocked(kBlinkInfinite, 500);
            break;
        default:
            ESP_LOGW(TAG, "Unknown LED state: %d", device_state);
            return;
    }
}

void Es3c28pLed::OnStateChanged() {
    if (led_strip_ == nullptr) {
        return;
    }
    int device_state = static_cast<int>(Application::GetInstance().GetDeviceState());
    bool reset_manual = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bool state_changed = device_state != last_state_;
        if (state_changed) {
            int previous_state = last_state_;
            last_state_ = device_state;
            // Manual mode survives the whole dialog, including the automatic
            // return to listening after speaking (follow-up listening), and
            // idle. It resets only when a new dialog starts out of idle or the
            // device enters a system state, so standard state colors return.
            bool system_state = device_state == kDeviceStateStarting ||
                                device_state == kDeviceStateWifiConfiguring ||
                                device_state == kDeviceStateActivating ||
                                device_state == kDeviceStateUpgrading ||
                                device_state == kDeviceStateAudioTesting;
            bool new_dialog =
                previous_state == kDeviceStateIdle && device_state != kDeviceStateIdle;
            if (manual_mode_ && (system_state || new_dialog)) {
                manual_mode_ = false;
                manual_on_ = false;
                reset_manual = true;
            }
        }
        if (manual_mode_) {
            // Same-state refreshes (e.g. VAD change while listening) and idle
            // transitions must not overwrite the manual color.
            return;
        }
        ApplyAutoStateLocked(device_state);
    }
    if (reset_manual) {
        ESP_LOGI(TAG, "Manual LED mode reset on device state change (state %d)", device_state);
    }
}

void Es3c28pLed::SetColor(uint8_t r, uint8_t g, uint8_t b) {
    if (led_strip_ == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manual_mode_ = true;
        manual_on_ = true;
        manual_r_ = r;
        manual_g_ = g;
        manual_b_ = b;
        r_ = r;
        g_ = g;
        b_ = b;
        active_brightness_percent_ = manual_brightness_percent_;
        StopBlinkLocked();
        WriteColorLocked();
    }
    ESP_LOGI(TAG, "Manual LED color: R=%u G=%u B=%u, brightness %u%%", r, g, b,
             manual_brightness_percent_);
}

void Es3c28pLed::SetBrightness(uint8_t percent) {
    if (led_strip_ == nullptr) {
        return;
    }
    if (percent > 100) {
        percent = 100;
    }
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manual_mode_ = true;
        manual_on_ = true;
        manual_brightness_percent_ = percent;
        r = manual_r_;
        g = manual_g_;
        b = manual_b_;
        r_ = r;
        g_ = g;
        b_ = b;
        active_brightness_percent_ = percent;
        StopBlinkLocked();
        WriteColorLocked();
    }
    ESP_LOGI(TAG, "Manual LED brightness: %u%% (R=%u G=%u B=%u)", percent, r, g, b);
}

void Es3c28pLed::TurnOff() {
    if (led_strip_ == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manual_mode_ = true;
        manual_on_ = false;
        StopBlinkLocked();
        ClearLocked();
    }
    ESP_LOGI(TAG, "Manual LED turned off");
}

void Es3c28pLed::SetAutoMode() {
    if (led_strip_ == nullptr) {
        return;
    }
    int device_state = static_cast<int>(Application::GetInstance().GetDeviceState());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        manual_mode_ = false;
        manual_on_ = false;
        last_state_ = device_state;
        ApplyAutoStateLocked(device_state);
    }
    ESP_LOGI(TAG, "LED automatic mode restored (state %d)", device_state);
}

Es3c28pLed::State Es3c28pLed::GetState() {
    std::lock_guard<std::mutex> lock(mutex_);
    State state;
    state.manual = manual_mode_;
    state.manual_on = manual_on_;
    state.red = manual_r_;
    state.green = manual_g_;
    state.blue = manual_b_;
    state.brightness = manual_brightness_percent_;
    return state;
}
