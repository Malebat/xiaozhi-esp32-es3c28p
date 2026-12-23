#include "es3c28p_led.h"

#include "application.h"

#include <esp_log.h>

#define TAG "Es3c28pLed"

Es3c28pLed::Es3c28pLed(gpio_num_t gpio, uint8_t brightness_percent)
    : gpio_(gpio), brightness_percent_(brightness_percent > 100 ? 100 : brightness_percent) {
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
    ESP_LOGI(TAG, "LED initialized on GPIO%d, default brightness %u%%", gpio_, brightness_percent_);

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

void Es3c28pLed::SetColor(uint8_t r, uint8_t g, uint8_t b) {
    r_ = r;
    g_ = g;
    b_ = b;
}

void Es3c28pLed::WriteColorLocked() {
    if (led_strip_ == nullptr) {
        return;
    }
    uint8_t r = static_cast<uint8_t>((static_cast<uint32_t>(r_) * brightness_percent_) / 100);
    uint8_t g = static_cast<uint8_t>((static_cast<uint32_t>(g_) * brightness_percent_) / 100);
    uint8_t b = static_cast<uint8_t>((static_cast<uint32_t>(b_) * brightness_percent_) / 100);
    led_strip_set_pixel(led_strip_, 0, r, g, b);
    led_strip_refresh(led_strip_);
}

void Es3c28pLed::ClearLocked() {
    if (led_strip_ != nullptr) {
        led_strip_clear(led_strip_);
    }
}

void Es3c28pLed::TurnOn() {
    if (led_strip_ == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (blink_timer_ != nullptr) {
        esp_timer_stop(blink_timer_);
    }
    WriteColorLocked();
}

void Es3c28pLed::TurnOff() {
    if (led_strip_ == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (blink_timer_ != nullptr) {
        esp_timer_stop(blink_timer_);
    }
    ClearLocked();
}

void Es3c28pLed::StartBlinkTask(int times, int interval_ms) {
    if (led_strip_ == nullptr || blink_timer_ == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(blink_timer_);
    blink_counter_ = times * 2;
    blink_interval_ms_ = interval_ms;
    esp_timer_start_periodic(blink_timer_, interval_ms * 1000);
}

void Es3c28pLed::OnBlinkTimer() {
    std::lock_guard<std::mutex> lock(mutex_);
    blink_counter_--;
    if (blink_counter_ & 1) {
        WriteColorLocked();
    } else {
        ClearLocked();
        if (blink_counter_ == 0) {
            esp_timer_stop(blink_timer_);
        }
    }
}

void Es3c28pLed::OnStateChanged() {
    auto& app = Application::GetInstance();
    auto device_state = app.GetDeviceState();
    switch (device_state) {
        case kDeviceStateStarting:
            SetColor(0, 0, 255);
            StartBlinkTask(kBlinkInfinite, 100);
            break;
        case kDeviceStateWifiConfiguring:
            SetColor(0, 0, 255);
            StartBlinkTask(kBlinkInfinite, 500);
            break;
        case kDeviceStateIdle:
            TurnOff();
            break;
        case kDeviceStateConnecting:
            SetColor(0, 0, 255);
            TurnOn();
            break;
        case kDeviceStateListening:
        case kDeviceStateAudioTesting:
            SetColor(255, 0, 0);
            TurnOn();
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            SetColor(0, 255, 0);
            TurnOn();
            break;
        case kDeviceStateUpgrading:
            SetColor(0, 255, 0);
            StartBlinkTask(kBlinkInfinite, 100);
            break;
        case kDeviceStateActivating:
            SetColor(0, 255, 0);
            StartBlinkTask(kBlinkInfinite, 500);
            break;
        default:
            ESP_LOGW(TAG, "Unknown LED state: %d", device_state);
            return;
    }
}
