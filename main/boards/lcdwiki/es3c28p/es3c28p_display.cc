#include "es3c28p_display.h"

#include "application.h"
#include "config.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <cstdio>

#define TAG "Es3c28pDisplay"

void Es3c28pDisplay::SetupUI() {
    SpiLcdDisplay::SetupUI();

    DisplayLockGuard lock(this);

    // Do not set an explicit font or text color on these labels: the text font
    // is swapped at runtime when assets are loaded (SetTextFont -> SetTheme),
    // and an explicit pointer to the old built-in font would dangle. Inherited
    // styles from the screen stay valid across theme/font changes.

    // Battery percentage replaces the battery icon: keep the stock icon label
    // object (SetTheme and UpdateStatusBar still reference it) but hide it and
    // clear its glyph so only the numeric charge is shown.
    if (battery_label_ != nullptr) {
        lv_label_set_text(battery_label_, "");
        lv_obj_add_flag(battery_label_, LV_OBJ_FLAG_HIDDEN);
    }

    // Lift the Wi-Fi/network glyph by 4 px. It sits in a flex row, where
    // translate offsets are not reliably visible, so use a layout margin pair
    // (-4 top / +4 bottom): the flex box keeps its height but the item is
    // centered 4 px higher.
    if (network_label_ != nullptr) {
        lv_obj_set_style_margin_top(network_label_, -4, 0);
        lv_obj_set_style_margin_bottom(network_label_, 4, 0);
    }

    // Battery percentage sits in the right icon group.
    // The base top bar creates [network_label_, right_icons].
    lv_obj_t* right_icons = top_bar_ != nullptr ? lv_obj_get_child(top_bar_, 1) : nullptr;
    if (right_icons != nullptr) {
        battery_percent_label_ = lv_label_create(right_icons);
        lv_label_set_text(battery_percent_label_, "--%");
        lv_obj_set_style_margin_left(battery_percent_label_, 4, 0);
    }

    // Temperature sits just right of the Wi-Fi/network icon. Ignore the flex
    // layout of top_bar_ so the battery/status arrangement stays unchanged.
    if (top_bar_ != nullptr && network_label_ != nullptr) {
        temperature_label_ = lv_label_create(top_bar_);
        lv_obj_add_flag(temperature_label_, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_label_set_text(temperature_label_, "--°C");
        lv_obj_align_to(temperature_label_, network_label_, LV_ALIGN_OUT_RIGHT_MID, 4, 4);
    }

    // The stock chat UI has no touch handlers at all, and its overlay widgets
    // (emoji box, status bar, bottom bar, chat bubbles) swallow clicks before
    // they can reach the screen or content area. Listen on the LVGL pointer
    // input device instead, so a tap anywhere on the panel reaches us no
    // matter which widget happens to be on top.
    lv_indev_t* touch = nullptr;
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            touch = indev;
            break;
        }
    }
    if (touch == nullptr) {
        ESP_LOGW(TAG, "No pointer input device found; touch tap handler not installed");
        return;
    }

    lv_indev_add_event_cb(touch, OnTap, LV_EVENT_CLICKED, touch);
    ESP_LOGI(TAG, "Touch tap handler installed");
}

void Es3c28pDisplay::UpdateStatusBar(bool update_all) {
    LvglDisplay::UpdateStatusBar(update_all);

    {
        // The network icon appears after SetupUI(); keep the temperature label
        // anchored to its right edge as the icon text changes. The +4 px y
        // offset cancels the network icon's own 4 px upward shift, so the
        // temperature text stays at its original height.
        DisplayLockGuard lock(this);
        if (temperature_label_ != nullptr && network_label_ != nullptr) {
            lv_obj_align_to(temperature_label_, network_label_, LV_ALIGN_OUT_RIGHT_MID, 4, 4);
        }
    }

    const int64_t now_us = esp_timer_get_time();
    const int64_t interval_us = static_cast<int64_t>(TELEMETRY_UPDATE_INTERVAL_MS) * 1000;
    if (!update_all && last_telemetry_update_us_ != 0 &&
        now_us - last_telemetry_update_us_ < interval_us) {
        return;
    }
    last_telemetry_update_us_ = now_us;

    auto& board = Board::GetInstance();

    int battery_level = 0;
    bool charging = false;
    bool discharging = false;
    const bool have_battery = board.GetBatteryLevel(battery_level, charging, discharging);

    float temperature = 0.0f;
    const bool have_temperature = board.GetTemperature(temperature);

    char battery_text[8];
    if (have_battery) {
        snprintf(battery_text, sizeof(battery_text), "%d%%", battery_level);
    } else {
        snprintf(battery_text, sizeof(battery_text), "--%%");
    }

    char temperature_text[16];
    if (have_temperature) {
        snprintf(temperature_text, sizeof(temperature_text), "%.0f°C", temperature);
    } else {
        snprintf(temperature_text, sizeof(temperature_text), "--°C");
    }

    DisplayLockGuard lock(this);
    if (battery_percent_label_ != nullptr) {
        if (have_battery) {
            lv_obj_remove_flag(battery_percent_label_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(battery_percent_label_, battery_text);
        } else {
            lv_obj_add_flag(battery_percent_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (temperature_label_ != nullptr) {
        if (have_temperature) {
            lv_obj_remove_flag(temperature_label_, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(temperature_label_, temperature_text);
        } else {
            lv_obj_add_flag(temperature_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (have_battery && have_temperature) {
        ESP_LOGI(TAG, "Telemetry: battery=%d%%%s, chip=%.1f°C", battery_level,
                 charging ? " (charging)" : "", temperature);
    } else if (have_battery) {
        ESP_LOGI(TAG, "Telemetry: battery=%d%%%s, chip=n/a", battery_level,
                 charging ? " (charging)" : "");
    } else if (have_temperature) {
        ESP_LOGI(TAG, "Telemetry: battery=n/a, chip=%.1f°C", temperature);
    }
}

void Es3c28pDisplay::OnTap(lv_event_t* event) {
    auto* indev = static_cast<lv_indev_t*>(lv_event_get_user_data(event));
    if (indev != nullptr) {
        lv_point_t point;
        lv_indev_get_point(indev, &point);
        ESP_LOGI(TAG, "Tap at (%d, %d)", static_cast<int>(point.x), static_cast<int>(point.y));
        // Consume the click so the widget under the finger does not also react.
        lv_indev_stop_processing(indev);
    }
    Application::GetInstance().ToggleChatState();
}
