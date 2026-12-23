#include "es3c28p_display.h"

#include "application.h"
#include "audio_codec.h"
#include "backlight.h"
#include "board.h"
#include "config.h"
#include "lvgl_theme.h"
#include "settings.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <material_symbols.h>

#include <algorithm>
#include <cstdio>

#define TAG "Es3c28pDisplay"

LV_FONT_DECLARE(font_noto_sans_basic_14_1);

namespace {
std::string FitPlayerText(const std::string& text, int32_t max_width) {
    const lv_font_t* font = &font_noto_sans_basic_14_1;
    lv_point_t size = {};
    lv_text_get_size(&size, text.c_str(), font, 0, 0, 10000, LV_TEXT_FLAG_NONE);
    if (size.x <= max_width) {
        return text;
    }
    std::string result = text;
    while (!result.empty()) {
        while (!result.empty() && (static_cast<unsigned char>(result.back()) & 0xC0) == 0x80) {
            result.pop_back();
        }
        if (!result.empty()) {
            result.pop_back();
        }
        std::string candidate = result + "...";
        lv_text_get_size(&size, candidate.c_str(), font, 0, 0, 10000, LV_TEXT_FLAG_NONE);
        if (size.x <= max_width) {
            return candidate;
        }
    }
    return "...";
}
}  // namespace

namespace {
constexpr int kVolumeApplyIntervalUs = 100 * 1000;
constexpr int kTapSuppressAfterPanelCloseUs = 300 * 1000;
constexpr int64_t kBacklightOffSettleUs = 1500 * 1000;
constexpr int kVolumePanelWidth = 250;
constexpr int kVolumePanelHeight = 88;
constexpr int kTopButtonSize = 28;
constexpr int kPanelButtonSize = 32;
constexpr int kDefaultVolume = 70;
constexpr int kDefaultBrightness = 75;

bool IsStartupUiState() {
    auto state = Application::GetInstance().GetDeviceState();
    return state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring ||
           state == kDeviceStateActivating;
}
}  // namespace

void Es3c28pDisplay::SetupUI() {
    SpiLcdDisplay::SetupUI();

    DisplayLockGuard lock(this);

    // Shift the top-bar clock/status slot left per design review (-15 then -1).
    if (status_label_ != nullptr) {
        lv_obj_align(status_label_, LV_ALIGN_CENTER, -16, 0);
    }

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

    // The stock mute glyph is replaced by the volume button below, which shows
    // the same muted/unmuted state and opens the volume panel.
    if (mute_label_ != nullptr) {
        lv_label_set_text(mute_label_, "");
        lv_obj_add_flag(mute_label_, LV_OBJ_FLAG_HIDDEN);
    }

    // The WeChat layout paints the assistant emotion (a large emoji image or
    // glyph) centred over the chat bubbles, which covers the text on this small
    // 320x240 screen. Keep the emotion objects allocated (SetTheme and
    // ShowEmotion reference them) but never show them, and mark the emotion as
    // image-backed so ShowEmotion() does not fall back to the glyph label.
    emotion_uses_image_ = true;
    if (emoji_label_ != nullptr) {
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emoji_image_ != nullptr) {
        lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
    }

    // Weather widget is created before the notification/status labels and the
    // volume controls so those stay above it when they share screen space.
    CreateWeatherUi();

    // Notifications such as "Connecting to <SSID>..." and "Connected to
    // <SSID>" used to be drawn by status_bar_ on top of the top-bar row,
    // overlapping the clock and status icons. Reparent the notification label
    // to the screen and place it just below the top bar, with room for wider
    // connection messages so they do not wrap over the status area.
    if (notification_label_ != nullptr) {
        lv_obj_set_parent(notification_label_, lv_screen_active());
        lv_obj_set_width(notification_label_, LV_HOR_RES - 16);
        PositionBelowTopBar(notification_label_);
    }

    // Startup status texts ("Checking for new version...", "Loading
    // protocol...", "Activating...") are sent through SetStatus() and would
    // otherwise replace/overlap the clock in the top bar. Keep a dedicated
    // label below the top bar for them; the stock status_label_ remains
    // reserved for the idle clock and in-dialog states.
    status_message_label_ = lv_label_create(lv_screen_active());
    lv_obj_set_width(status_message_label_, LV_HOR_RES - 16);
    lv_obj_set_style_text_align(status_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(status_message_label_, "");
    lv_obj_add_flag(status_message_label_, LV_OBJ_FLAG_HIDDEN);
    PositionBelowTopBar(status_message_label_);

    // Lift the Wi-Fi/network glyph by 4 px. It sits in a flex row, where
    // translate offsets are not reliably visible, so use a layout margin pair
    // (-4 top / +4 bottom): the flex box keeps its height but the item is
    // centered 4 px higher.
    if (network_label_ != nullptr) {
        lv_obj_set_style_margin_top(network_label_, -4, 0);
        lv_obj_set_style_margin_bottom(network_label_, 4, 0);
    }

    // Battery percentage sits in the right icon group.
    // The base top bar creates [network_label_, right_icons]. Leave room on
    // the right for the screen-level volume button so the speaker icon owns
    // the top-right corner and the charge is shifted slightly left.
    lv_obj_t* right_icons = top_bar_ != nullptr ? lv_obj_get_child(top_bar_, 1) : nullptr;
    if (right_icons != nullptr) {
        lv_obj_set_style_margin_right(right_icons, 66, 0);

        battery_percent_label_ = lv_label_create(right_icons);
        lv_label_set_text(battery_percent_label_, "--%");
        lv_obj_set_style_margin_left(battery_percent_label_, 4, 0);
    }
    CreateVolumeUi();
    CreatePlayerUi();

    // Temperature sits just right of the Wi-Fi/network icon. Ignore the flex
    // layout of top_bar_ so the battery/status arrangement stays unchanged.
    if (top_bar_ != nullptr && network_label_ != nullptr) {
        temperature_label_ = lv_label_create(top_bar_);
        lv_obj_add_flag(temperature_label_, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_label_set_text(temperature_label_, "--°C");
        lv_obj_align_to(temperature_label_, network_label_, LV_ALIGN_OUT_RIGHT_MID, 5, 4);
    }

    // Belt and braces for the messenger-style chat: have newly created
    // containers/bubbles bubble click events up to the chat area instead of
    // swallowing them.
    if (content_ != nullptr) {
        lv_obj_add_event_cb(
            content_,
            [](lv_event_t* event) {
                auto* chat = static_cast<lv_obj_t*>(lv_event_get_user_data(event));
                uint32_t count = lv_obj_get_child_cnt(chat);
                if (count > 0) {
                    lv_obj_t* child = lv_obj_get_child(chat, count - 1);
                    if (child != nullptr) {
                        lv_obj_add_flag(child, LV_OBJ_FLAG_EVENT_BUBBLE);
                    }
                }
            },
            LV_EVENT_CHILD_CREATED, content_);
    }

    // The stock chat UI has no touch handlers of its own, and its overlay
    // widgets (emoji box, status bar, bottom bar, chat bubbles) swallow clicks
    // before they reach the screen. Listen on the LVGL pointer input device so
    // taps anywhere outside the volume controls reach the tap recognizer. Only
    // LV_EVENT_SHORT_CLICKED is used for taps: LVGL does not send it for
    // scrolling/dragging or long presses.
    touch_indev_ = nullptr;
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            touch_indev_ = indev;
            break;
        }
    }
    if (touch_indev_ == nullptr) {
        ESP_LOGW(TAG, "No pointer input device found; touch tap handler not installed");
        return;
    }

    esp_timer_create_args_t timer_args = {};
    timer_args.callback = SingleTapTimerCallback;
    timer_args.arg = this;
    timer_args.dispatch_method = ESP_TIMER_TASK;
    timer_args.name = "es3c28p_tap";
    timer_args.skip_unhandled_events = true;
    esp_err_t err = esp_timer_create(&timer_args, &single_tap_timer_);
    if (err != ESP_OK) {
        single_tap_timer_ = nullptr;
        ESP_LOGW(TAG, "Failed to create single tap timer: %s", esp_err_to_name(err));
    }

    lv_indev_add_event_cb(touch_indev_, OnShortClick, LV_EVENT_SHORT_CLICKED, this);
    lv_indev_add_event_cb(touch_indev_, OnClickConsume, LV_EVENT_CLICKED, this);
    lv_indev_add_event_cb(touch_indev_, OnIndevPressed, LV_EVENT_PRESSED, this);
    ESP_LOGI(TAG, "Touch tap handler installed (double tap window %d ms)", kTapDoubleWindowMs);
}

void Es3c28pDisplay::CreateVolumeUi() {
    // Helper for a transparent icon button with a hit area larger than its box.
    auto create_icon_button = [](lv_obj_t* parent, int32_t size, const char* glyph,
                                 lv_event_cb_t cb, void* user_data,
                                 lv_obj_t** icon_out) -> lv_obj_t* {
        lv_obj_t* button = lv_obj_create(parent);
        lv_obj_set_size(button, size, size);
        lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(button, 0, 0);
        lv_obj_set_style_pad_all(button, 0, 0);
        lv_obj_set_style_radius(button, 8, 0);
        lv_obj_set_style_shadow_width(button, 0, 0);
        lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_ext_click_area(button, 8);
        lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, user_data);

        lv_obj_t* icon = lv_label_create(button);
        lv_label_set_text(icon, glyph);
        lv_obj_center(icon);
        if (icon_out != nullptr) {
            *icon_out = icon;
        }
        return button;
    };

    // Top-right button: opens/closes the volume panel. It is a child of the
    // active screen rather than the top-bar flex row: the full-width status
    // bar is created later on top of top_bar_ and would swallow taps aimed at
    // any widget inside the bar. Keeping it on the screen layer also lets the
    // button sit in the very corner while the battery stays in the flex row.
    volume_button_ =
        create_icon_button(lv_screen_active(), kTopButtonSize, MATERIAL_SYMBOLS_VOLUME_UP,
                           OnVolumeButtonClicked, this, &volume_button_icon_);
    lv_obj_align(volume_button_, LV_ALIGN_TOP_RIGHT, -7, 3);
    lv_obj_set_ext_click_area(volume_button_, 10);

    // Floating panel above the chat area, hidden until the top-bar button is
    // tapped. It is a child of the active screen so it stays above the chat
    // container and never receives chat tap handling.
    volume_panel_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(volume_panel_, kVolumePanelWidth, kVolumePanelHeight);
    lv_obj_align(volume_panel_, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_set_style_bg_opa(volume_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(volume_panel_, 12, 0);
    lv_obj_set_style_border_width(volume_panel_, 1, 0);
    lv_obj_set_style_pad_all(volume_panel_, 0, 0);
    lv_obj_set_style_shadow_width(volume_panel_, 14, 0);
    lv_obj_set_style_shadow_offset_y(volume_panel_, 3, 0);
    lv_obj_set_style_shadow_opa(volume_panel_, LV_OPA_30, 0);
    lv_obj_set_style_shadow_color(volume_panel_, lv_color_black(), 0);
    lv_obj_remove_flag(volume_panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN);

    // Title row: only the numeric percentage and the close button; the
    // speaker glyph is already on the top-bar button, and a second glyph here
    // overlapped the value on this panel width.
    volume_percent_label_ = lv_label_create(volume_panel_);
    lv_label_set_text(volume_percent_label_, "70%");
    lv_obj_align(volume_percent_label_, LV_ALIGN_TOP_LEFT, 12, 6);

    volume_close_button_ = create_icon_button(volume_panel_, 28, MATERIAL_SYMBOLS_CLOSE,
                                              OnVolumeCloseClicked, this, &volume_close_icon_);
    lv_obj_align(volume_close_button_, LV_ALIGN_TOP_RIGHT, -8, 6);

    mute_button_ = create_icon_button(volume_panel_, kPanelButtonSize, MATERIAL_SYMBOLS_VOLUME_UP,
                                      OnMuteClicked, this, &mute_button_icon_);
    lv_obj_align(mute_button_, LV_ALIGN_BOTTOM_LEFT, 10, -8);

    volume_slider_ = lv_slider_create(volume_panel_);
    lv_slider_set_range(volume_slider_, 0, 100);
    lv_obj_set_size(volume_slider_, 182, 8);
    lv_obj_align_to(volume_slider_, mute_button_, LV_ALIGN_OUT_RIGHT_MID, 10, 0);
    lv_obj_set_ext_click_area(volume_slider_, 12);
    lv_obj_set_style_pad_all(volume_slider_, 4, LV_PART_KNOB);
    lv_obj_add_event_cb(volume_slider_, OnVolumeSliderValueChanged, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(volume_slider_, OnVolumeSliderReleased, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(volume_slider_, OnVolumeSliderReleased, LV_EVENT_PRESS_LOST, this);

    ApplyThemeToVolumeUi();
    last_shown_volume_.store(kDefaultVolume);
    RefreshVolumeUi(kDefaultVolume, true);
}

void Es3c28pDisplay::CreateWeatherUi() {
    lv_obj_t* screen = lv_screen_active();

    weather_box_ = lv_obj_create(screen);
    lv_obj_set_size(weather_box_, 296, 92);
    lv_obj_align(weather_box_, LV_ALIGN_TOP_MID, 0, 74);
    lv_obj_set_style_radius(weather_box_, 12, 0);
    lv_obj_set_style_bg_opa(weather_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(weather_box_, 0, 0);
    lv_obj_set_style_pad_all(weather_box_, 0, 0);
    lv_obj_set_style_shadow_width(weather_box_, 0, 0);
    lv_obj_remove_flag(weather_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(weather_box_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(weather_box_, LV_OBJ_FLAG_HIDDEN);

    auto make_shape = [](lv_obj_t* parent, int x, int y, int w, int h, int radius,
                         uint32_t color) -> lv_obj_t* {
        lv_obj_t* obj = lv_obj_create(parent);
        lv_obj_set_pos(obj, x, y);
        lv_obj_set_size(obj, w, h);
        lv_obj_set_style_radius(obj, radius, 0);
        lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
        lv_obj_set_style_border_width(obj, 0, 0);
        lv_obj_set_style_pad_all(obj, 0, 0);
        lv_obj_set_style_shadow_width(obj, 0, 0);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
        return obj;
    };

    weather_icon_ = make_shape(weather_box_, 8, 8, 46, 46, 0, 0xFFFFFF);
    lv_obj_set_style_bg_opa(weather_icon_, LV_OPA_TRANSP, 0);

    weather_icon_sun_ = make_shape(weather_icon_, 13, 10, 20, 20, 10, 0xFFB300);

    weather_icon_cloud_ = make_shape(weather_icon_, 2, 6, 42, 26, 0, 0xFFFFFF);
    lv_obj_set_style_bg_opa(weather_icon_cloud_, LV_OPA_TRANSP, 0);
    make_shape(weather_icon_cloud_, 1, 12, 40, 14, 7, 0x90A4AE);
    make_shape(weather_icon_cloud_, 8, 1, 16, 16, 8, 0x90A4AE);
    make_shape(weather_icon_cloud_, 20, 0, 18, 18, 9, 0x90A4AE);

    weather_icon_rain_ = make_shape(weather_icon_, 2, 32, 42, 10, 0, 0xFFFFFF);
    lv_obj_set_style_bg_opa(weather_icon_rain_, LV_OPA_TRANSP, 0);
    make_shape(weather_icon_rain_, 8, 0, 3, 8, 1, 0x42A5F5);
    make_shape(weather_icon_rain_, 19, 0, 3, 8, 1, 0x42A5F5);
    make_shape(weather_icon_rain_, 30, 0, 3, 8, 1, 0x42A5F5);

    weather_icon_snow_ = make_shape(weather_icon_, 2, 32, 42, 10, 0, 0xFFFFFF);
    lv_obj_set_style_bg_opa(weather_icon_snow_, LV_OPA_TRANSP, 0);
    make_shape(weather_icon_snow_, 9, 1, 5, 5, 2, 0x4FC3F7);
    make_shape(weather_icon_snow_, 20, 1, 5, 5, 2, 0x4FC3F7);
    make_shape(weather_icon_snow_, 31, 1, 5, 5, 2, 0x4FC3F7);

    weather_icon_fog_ = make_shape(weather_icon_, 2, 32, 42, 10, 0, 0xFFFFFF);
    lv_obj_set_style_bg_opa(weather_icon_fog_, LV_OPA_TRANSP, 0);
    make_shape(weather_icon_fog_, 4, 1, 26, 3, 1, 0x90A4AE);
    make_shape(weather_icon_fog_, 12, 6, 22, 3, 1, 0x90A4AE);

    weather_icon_bolt_ = lv_label_create(weather_icon_);
    lv_label_set_text(weather_icon_bolt_, "!");
    lv_obj_set_style_text_color(weather_icon_bolt_, lv_color_hex(0xFFB300), 0);
    lv_obj_set_pos(weather_icon_bolt_, 28, 16);

    weather_temp_label_ = lv_label_create(weather_box_);
    lv_obj_set_pos(weather_temp_label_, 61, 10);
    lv_label_set_text(weather_temp_label_, "--°C");

    weather_desc_label_ = lv_label_create(weather_box_);
    lv_obj_set_pos(weather_desc_label_, 124, 10);
    lv_obj_set_width(weather_desc_label_, 162);
    lv_label_set_long_mode(weather_desc_label_, LV_LABEL_LONG_DOT);
    lv_label_set_text(weather_desc_label_, "loading...");

    weather_feels_label_ = lv_label_create(weather_box_);
    lv_obj_set_pos(weather_feels_label_, 14, 52);
    lv_label_set_text(weather_feels_label_, "");

    weather_range_label_ = lv_label_create(weather_box_);
    lv_obj_set_pos(weather_range_label_, 112, 52);
    lv_obj_set_width(weather_range_label_, 170);
    lv_obj_set_style_text_align(weather_range_label_, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(weather_range_label_, "");

    ApplyThemeToWeatherUi();
    UpdateWeatherLabels();
}

void Es3c28pDisplay::ApplyThemeToWeatherUi() {
    auto* theme = static_cast<LvglTheme*>(current_theme_);
    if (theme == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    if (weather_box_ != nullptr) {
        lv_obj_set_style_bg_color(weather_box_, theme->chat_background_color(), 0);
    }
}

void Es3c28pDisplay::ShowWeatherIcon(WeatherIcon icon, bool valid) {
    bool sun = false;
    bool cloud = false;
    bool rain = false;
    bool snow = false;
    bool fog = false;
    bool bolt = false;

    if (valid) {
        switch (icon) {
            case WeatherIcon::Clear:
                sun = true;
                break;
            case WeatherIcon::PartlyCloudy:
                sun = true;
                cloud = true;
                break;
            case WeatherIcon::Cloudy:
                cloud = true;
                break;
            case WeatherIcon::Fog:
                cloud = true;
                fog = true;
                break;
            case WeatherIcon::Rain:
                cloud = true;
                rain = true;
                break;
            case WeatherIcon::Snow:
                cloud = true;
                snow = true;
                break;
            case WeatherIcon::Thunder:
                cloud = true;
                bolt = true;
                break;
            default:
                cloud = true;
                break;
        }
    } else {
        cloud = true;
    }

    auto show = [](lv_obj_t* obj, bool visible) {
        if (obj == nullptr) {
            return;
        }
        if (visible) {
            lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        }
    };
    show(weather_icon_sun_, sun);
    show(weather_icon_cloud_, cloud);
    show(weather_icon_rain_, rain);
    show(weather_icon_snow_, snow);
    show(weather_icon_fog_, fog);
    show(weather_icon_bolt_, bolt);

    if (sun && weather_icon_sun_ != nullptr) {
        if (icon == WeatherIcon::PartlyCloudy) {
            lv_obj_set_pos(weather_icon_sun_, 22, 2);
        } else {
            lv_obj_set_pos(weather_icon_sun_, 13, 10);
        }
    }
}

void Es3c28pDisplay::UpdateWeatherLabels() {
    DisplayLockGuard lock(this);
    if (weather_temp_label_ == nullptr || weather_desc_label_ == nullptr ||
        weather_feels_label_ == nullptr || weather_range_label_ == nullptr) {
        return;
    }

    char buffer[48];
    if (weather_info_.valid) {
        snprintf(buffer, sizeof(buffer), "%d°C", weather_info_.temperature_c);
        lv_label_set_text(weather_temp_label_, buffer);
        if (weather_info_.has_wind && weather_info_.has_wind_direction) {
            snprintf(buffer, sizeof(buffer), "wind %.1f m/s %s", weather_info_.wind_ms,
                     WeatherService::DirectionForDegrees(weather_info_.wind_direction_deg));
            lv_label_set_text(weather_desc_label_, buffer);
        } else if (weather_info_.has_wind) {
            snprintf(buffer, sizeof(buffer), "wind %.1f m/s", weather_info_.wind_ms);
            lv_label_set_text(weather_desc_label_, buffer);
        } else {
            lv_label_set_text(weather_desc_label_,
                              WeatherService::DescriptionForCode(weather_info_.weather_code));
        }
        if (weather_info_.stale) {
            lv_label_set_text(weather_feels_label_, "offline");
        } else {
            snprintf(buffer, sizeof(buffer), "feels %d°", weather_info_.apparent_c);
            lv_label_set_text(weather_feels_label_, buffer);
        }
        snprintf(buffer, sizeof(buffer), "min %d° max %d°", weather_info_.min_c,
                 weather_info_.max_c);
        lv_label_set_text(weather_range_label_, buffer);
        ShowWeatherIcon(WeatherService::IconForCode(weather_info_.weather_code), true);
    } else {
        lv_label_set_text(weather_temp_label_, "--°C");
        lv_label_set_text(weather_desc_label_,
                          weather_info_.stale ? "weather offline" : "loading...");
        lv_label_set_text(weather_feels_label_, "");
        lv_label_set_text(weather_range_label_, "");
        ShowWeatherIcon(WeatherIcon::Unknown, false);
    }
}

void Es3c28pDisplay::UpdateWeatherVisibility() {
    if (weather_box_ == nullptr) {
        return;
    }

    const bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    DisplayLockGuard lock(this);
    if (!idle && player_panel_ != nullptr && !lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(player_panel_, LV_OBJ_FLAG_HIDDEN);
    }
    const bool panel_open =
        volume_panel_ != nullptr && !lv_obj_has_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN);
    const bool player_open =
        player_panel_ != nullptr && !lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN);
    const bool low_battery =
        low_battery_popup_ != nullptr && !lv_obj_has_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
    const bool has_messages = content_ != nullptr && lv_obj_get_child_cnt(content_) > 0;
    const bool should_show = idle && !panel_open && !player_open && !low_battery && !has_messages;
    const bool hidden = lv_obj_has_flag(weather_box_, LV_OBJ_FLAG_HIDDEN);
    if (should_show && hidden) {
        lv_obj_remove_flag(weather_box_, LV_OBJ_FLAG_HIDDEN);
    } else if (!should_show && !hidden) {
        lv_obj_add_flag(weather_box_, LV_OBJ_FLAG_HIDDEN);
    }
}

void Es3c28pDisplay::SetWeatherInfo(const WeatherInfo& info) {
    DisplayLockGuard lock(this);
    weather_info_ = info;
    UpdateWeatherLabels();
    UpdateWeatherVisibility();
}

void Es3c28pDisplay::SetChatMessage(const char* role, const char* content) {
    LcdDisplay::SetChatMessage(role, content);
    UpdateWeatherVisibility();
}

void Es3c28pDisplay::RemoveChatMessage(const char* role, const char* content) {
    LcdDisplay::RemoveChatMessage(role, content);
    UpdateWeatherVisibility();
}

void Es3c28pDisplay::ClearChatMessages() {
    LcdDisplay::ClearChatMessages();
    UpdateWeatherVisibility();
}

void Es3c28pDisplay::PositionBelowTopBar(lv_obj_t* label) {
    if (label == nullptr) {
        return;
    }
    lv_obj_t* screen = lv_screen_active();
    lv_obj_update_layout(screen);
    if (top_bar_ != nullptr) {
        lv_obj_align_to(label, top_bar_, LV_ALIGN_OUT_BOTTOM_MID, 0, 4);
    } else {
        lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 40);
    }
}

void Es3c28pDisplay::SetStatus(const char* status) {
    if (status == nullptr) {
        return;
    }

    if (!IsStartupUiState() || status_message_label_ == nullptr) {
        {
            DisplayLockGuard lock(this);
            if (status_message_label_ != nullptr) {
                lv_obj_add_flag(status_message_label_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        LvglDisplay::SetStatus(status);
        UpdateWeatherVisibility();
        return;
    }

    DisplayLockGuard lock(this);
    if (notification_timer_ != nullptr && esp_timer_is_active(notification_timer_)) {
        esp_timer_stop(notification_timer_);
    }
    if (notification_label_ != nullptr) {
        lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (status_label_ != nullptr) {
        lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(status_message_label_, status);
    lv_obj_remove_flag(status_message_label_, LV_OBJ_FLAG_HIDDEN);
    PositionBelowTopBar(status_message_label_);
    last_status_update_time_ = std::chrono::system_clock::now();
    UpdateWeatherVisibility();
}

void Es3c28pDisplay::ShowNotification(const char* notification, int duration_ms) {
    {
        DisplayLockGuard lock(this);
        if (status_message_label_ != nullptr) {
            lv_obj_add_flag(status_message_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    LvglDisplay::ShowNotification(notification, duration_ms);
    UpdateWeatherVisibility();
}

void Es3c28pDisplay::CreatePlayerUi() {
    lv_obj_t* screen = lv_screen_active();

    auto make_icon_button = [](lv_obj_t* parent, int32_t size, const char* glyph, lv_event_cb_t cb,
                               void* user_data, lv_obj_t** icon_out) -> lv_obj_t* {
        lv_obj_t* button = lv_obj_create(parent);
        lv_obj_set_size(button, size, size);
        lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(button, 0, 0);
        lv_obj_set_style_pad_all(button, 0, 0);
        lv_obj_set_style_radius(button, 8, 0);
        lv_obj_set_style_shadow_width(button, 0, 0);
        lv_obj_set_style_bg_color(button, lv_color_hex(0x808080), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(button, LV_OPA_30, LV_STATE_PRESSED);
        lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_ext_click_area(button, 8);
        lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, user_data);

        lv_obj_t* icon = lv_label_create(button);
        lv_label_set_text(icon, glyph);
        lv_obj_center(icon);
        if (icon_out != nullptr) {
            *icon_out = icon;
        }
        return button;
    };

    // Screen-level button between the battery percentage and the volume button.
    player_button_ = make_icon_button(screen, 28, MATERIAL_SYMBOLS_MUSIC_NOTE,
                                      OnPlayerButtonClicked, this, &player_button_icon_);
    lv_obj_align(player_button_, LV_ALIGN_TOP_RIGHT, -39, 3);
    lv_obj_set_ext_click_area(player_button_, 8);

    player_panel_ = lv_obj_create(screen);
    lv_obj_set_size(player_panel_, 300, 194);
    lv_obj_align(player_panel_, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_style_radius(player_panel_, 12, 0);
    lv_obj_set_style_bg_opa(player_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(player_panel_, 1, 0);
    lv_obj_set_style_pad_all(player_panel_, 0, 0);
    lv_obj_set_style_shadow_width(player_panel_, 14, 0);
    lv_obj_set_style_shadow_offset_y(player_panel_, 3, 0);
    lv_obj_set_style_shadow_opa(player_panel_, LV_OPA_30, 0);
    lv_obj_set_style_shadow_color(player_panel_, lv_color_black(), 0);
    lv_obj_remove_flag(player_panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(player_panel_, LV_OBJ_FLAG_HIDDEN);

    player_title_label_ = lv_label_create(player_panel_);
    lv_obj_set_style_text_font(player_title_label_, &font_noto_sans_basic_14_1, 0);
    lv_obj_set_pos(player_title_label_, 12, 10);
    lv_obj_set_size(player_title_label_, 238, 18);
    lv_label_set_long_mode(player_title_label_, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(player_title_label_, "microSD player");

    player_close_button_ = make_icon_button(player_panel_, 28, MATERIAL_SYMBOLS_CLOSE,
                                            OnPlayerCloseClicked, this, &player_close_icon_);
    lv_obj_align(player_close_button_, LV_ALIGN_TOP_RIGHT, -6, 4);

    player_time_label_ = lv_label_create(player_panel_);
    lv_obj_set_style_text_font(player_time_label_, &font_noto_sans_basic_14_1, 0);
    lv_obj_set_pos(player_time_label_, 12, 36);
    lv_obj_set_size(player_time_label_, 110, 18);
    lv_label_set_long_mode(player_time_label_, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(player_time_label_, "--:-- / --:--");

    player_state_label_ = lv_label_create(player_panel_);
    lv_obj_set_style_text_font(player_state_label_, &font_noto_sans_basic_14_1, 0);
    lv_obj_set_pos(player_state_label_, 118, 36);
    lv_obj_set_size(player_state_label_, 170, 18);
    lv_obj_set_style_text_align(player_state_label_, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(player_state_label_, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(player_state_label_, "stopped");

    player_list_ = lv_obj_create(player_panel_);
    lv_obj_set_pos(player_list_, 10, 60);
    lv_obj_set_size(player_list_, 280, 86);
    lv_obj_set_style_radius(player_list_, 8, 0);
    lv_obj_set_style_bg_opa(player_list_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(player_list_, 0, 0);
    lv_obj_set_style_pad_all(player_list_, 2, 0);
    lv_obj_set_style_pad_row(player_list_, 2, 0);
    lv_obj_set_flex_flow(player_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(player_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(player_list_, LV_DIR_VER);

    const int button_y = 150;
    player_play_button_ = make_icon_button(player_panel_, 36, MATERIAL_SYMBOLS_PLAY_ARROW,
                                           OnPlayerPlayPauseClicked, this, &player_play_icon_);
    lv_obj_set_pos(player_play_button_, 54, button_y);
    player_stop_button_ = make_icon_button(player_panel_, 36, MATERIAL_SYMBOLS_STOP,
                                           OnPlayerStopClicked, this, &player_stop_icon_);
    lv_obj_set_pos(player_stop_button_, 106, button_y);
    player_next_button_ = make_icon_button(player_panel_, 36, MATERIAL_SYMBOLS_SKIP_NEXT,
                                           OnPlayerNextClicked, this, &player_next_icon_);
    lv_obj_set_pos(player_next_button_, 158, button_y);
    player_mode_button_ =
        make_icon_button(player_panel_, 36, "1", OnPlayerModeClicked, this, &player_mode_label_);
    lv_obj_set_pos(player_mode_button_, 210, button_y);
    if (player_mode_label_ != nullptr) {
        lv_obj_set_style_text_font(player_mode_label_, &font_noto_sans_basic_14_1, 0);
    }

    ApplyThemeToPlayerUi();
    RebuildPlayerList();
}

void Es3c28pDisplay::ApplyThemeToPlayerUi() {
    auto* theme = static_cast<LvglTheme*>(current_theme_);
    if (theme == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);

    const lv_font_t* icon_font =
        theme->icon_font() != nullptr ? theme->icon_font()->font() : nullptr;
    if (icon_font != nullptr) {
        for (lv_obj_t* label : {player_button_icon_, player_play_icon_, player_stop_icon_,
                                player_next_icon_, player_close_icon_}) {
            if (label != nullptr) {
                lv_obj_set_style_text_font(label, icon_font, 0);
            }
        }
    }
    if (player_panel_ != nullptr) {
        lv_obj_set_style_bg_color(player_panel_, theme->chat_background_color(), 0);
        lv_obj_set_style_border_color(player_panel_, theme->border_color(), 0);
    }
    if (player_list_ != nullptr) {
        lv_obj_set_style_bg_color(player_list_, theme->background_color(), 0);
    }
}

void Es3c28pDisplay::SetPlayerCallbacks(std::function<void()> on_toggle_pause,
                                        std::function<void()> on_stop,
                                        std::function<void()> on_next,
                                        std::function<void()> on_cycle_mode,
                                        std::function<void()> on_refresh,
                                        std::function<void(const std::string&)> on_play_file) {
    DisplayLockGuard lock(this);
    player_on_toggle_pause_ = std::move(on_toggle_pause);
    player_on_stop_ = std::move(on_stop);
    player_on_next_ = std::move(on_next);
    player_on_cycle_mode_ = std::move(on_cycle_mode);
    player_on_refresh_ = std::move(on_refresh);
    player_on_play_file_ = std::move(on_play_file);
}

void Es3c28pDisplay::SetPlayerTracks(const std::vector<std::string>& tracks) {
    DisplayLockGuard lock(this);
    player_tracks_ = tracks;
    RebuildPlayerList();
}

void Es3c28pDisplay::RebuildPlayerList() {
    if (player_list_ == nullptr) {
        return;
    }
    lv_obj_clean(player_list_);
    if (player_tracks_.empty()) {
        lv_obj_t* empty = lv_label_create(player_list_);
        lv_label_set_text(empty, "no audio files");
        return;
    }
    for (size_t i = 0; i < player_tracks_.size(); ++i) {
        lv_obj_t* row = lv_obj_create(player_list_);
        lv_obj_set_size(row, 274, 24);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_ext_click_area(row, 2);
        lv_obj_set_user_data(row, reinterpret_cast<void*>(i));
        lv_obj_add_event_cb(row, OnPlayerTrackClicked, LV_EVENT_CLICKED, this);

        const std::string& path = player_tracks_[i];
        std::string name = path;
        const std::string prefix = "/sdcard/";
        if (name.compare(0, prefix.size(), prefix) == 0) {
            name = name.substr(prefix.size());
        } else if (!name.empty() && name.front() == '/') {
            name.erase(name.begin());
        }
        std::string fitted = FitPlayerText(name, 250);
        lv_obj_t* label = lv_label_create(row);
        lv_obj_set_style_text_font(label, &font_noto_sans_basic_14_1, 0);
        lv_label_set_text(label, fitted.c_str());
        lv_obj_set_size(label, 256, 18);
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_CLIP);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 6, 0);
    }
    lv_obj_scroll_to_y(player_list_, 0, LV_ANIM_OFF);
}

void Es3c28pDisplay::UpdatePlayerPanel() {
    if (player_title_label_ == nullptr || player_time_label_ == nullptr ||
        player_state_label_ == nullptr) {
        return;
    }

    std::string name = player_status_.track;
    const std::string sd_prefix = "/sdcard/";
    if (name.compare(0, sd_prefix.size(), sd_prefix) == 0) {
        name = name.substr(sd_prefix.size());
    } else if (!name.empty() && name.front() == '/') {
        name.erase(name.begin());
    }
    std::string title = name.empty() ? "microSD player" : FitPlayerText(name, 230);
    lv_label_set_text(player_title_label_, title.c_str());

    if (player_status_.playing || player_status_.paused || player_status_.duration_ms > 0) {
        uint32_t pos_s = player_status_.position_ms / 1000;
        uint32_t dur_s = player_status_.duration_ms / 1000;
        char text[32];
        snprintf(text, sizeof(text), "%u:%02u / %u:%02u", static_cast<unsigned>(pos_s / 60),
                 static_cast<unsigned>(pos_s % 60), static_cast<unsigned>(dur_s / 60),
                 static_cast<unsigned>(dur_s % 60));
        lv_label_set_text(player_time_label_, text);
    } else {
        lv_label_set_text(player_time_label_, "--:-- / --:--");
    }

    std::string state_text = "stopped";
    if (player_status_.error) {
        state_text = player_status_.message.empty() ? "error" : player_status_.message;
    } else if (player_status_.paused) {
        state_text = "paused";
    } else if (player_status_.playing) {
        state_text = "playing";
    }
    std::string fitted_state = FitPlayerText(state_text, 160);
    lv_label_set_text(player_state_label_, fitted_state.c_str());

    if (player_play_icon_ != nullptr) {
        lv_label_set_text(player_play_icon_, (player_status_.playing && !player_status_.paused)
                                                 ? MATERIAL_SYMBOLS_PAUSE
                                                 : MATERIAL_SYMBOLS_PLAY_ARROW);
    }
    if (player_mode_label_ != nullptr) {
        lv_label_set_text(player_mode_label_, player_status_.mode_label.empty()
                                                  ? "1"
                                                  : player_status_.mode_label.c_str());
    }
}

void Es3c28pDisplay::NotePlayerPanelActivity() {
    player_panel_last_activity_us_.store(esp_timer_get_time());
}

void Es3c28pDisplay::SetPlayerStatus(const PlayerUiStatus& status) {
    DisplayLockGuard lock(this);
    player_status_ = status;
    UpdatePlayerPanel();
}

void Es3c28pDisplay::SetPlayerPanelVisible(bool visible) {
    if (player_panel_ == nullptr) {
        return;
    }
    bool opened = false;
    {
        DisplayLockGuard lock(this);
        if (visible) {
            if (volume_panel_ != nullptr && !lv_obj_has_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lv_obj_remove_flag(player_panel_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(player_panel_);
            if (player_button_ != nullptr) {
                lv_obj_move_foreground(player_button_);
            }
            NotePlayerPanelActivity();
            opened = true;
        } else {
            lv_obj_add_flag(player_panel_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    UpdateWeatherVisibility();
    ESP_LOGI(TAG, "Player panel %s", visible ? "opened" : "closed");
    if (opened && player_on_refresh_) {
        player_on_refresh_();
    }
}

void Es3c28pDisplay::TogglePlayerPanel() {
    if (player_panel_ == nullptr) {
        return;
    }
    SetPlayerPanelVisible(lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN));
}

void Es3c28pDisplay::ApplyThemeToVolumeUi() {
    auto* theme = static_cast<LvglTheme*>(current_theme_);
    if (theme == nullptr) {
        return;
    }

    DisplayLockGuard lock(this);

    const lv_font_t* icon_font =
        theme->icon_font() != nullptr ? theme->icon_font()->font() : nullptr;
    if (icon_font != nullptr) {
        for (lv_obj_t* label : {volume_button_icon_, mute_button_icon_, volume_close_icon_}) {
            if (label != nullptr) {
                lv_obj_set_style_text_font(label, icon_font, 0);
            }
        }
    }

    if (volume_panel_ != nullptr) {
        lv_obj_set_style_bg_color(volume_panel_, theme->chat_background_color(), 0);
        lv_obj_set_style_border_color(volume_panel_, theme->border_color(), 0);
    }
    if (volume_slider_ != nullptr) {
        lv_obj_set_style_bg_color(volume_slider_, theme->border_color(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(volume_slider_, LV_OPA_30, LV_PART_MAIN);
        lv_obj_set_style_bg_color(volume_slider_, lv_color_hex(0x2196F3), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(volume_slider_, lv_color_hex(0x2196F3), LV_PART_KNOB);
    }
}

void Es3c28pDisplay::SetTheme(Theme* theme) {
    LcdDisplay::SetTheme(theme);
    ApplyThemeToVolumeUi();
    ApplyThemeToWeatherUi();
    ApplyThemeToPlayerUi();
    {
        DisplayLockGuard lock(this);
        PositionBelowTopBar(notification_label_);
        PositionBelowTopBar(status_message_label_);
    }
}

bool Es3c28pDisplay::SetEmotion(const char* emotion) {
    // Suppress the centred emotion overlay: on 320x240 it hides the chat
    // bubbles. SetEmotion is expected to succeed, so report success without
    // rendering anything.
    DisplayLockGuard lock(this);
    if (gif_controller_) {
        gif_controller_->Stop();
        gif_controller_.reset();
    }
    if (emoji_image_ != nullptr) {
        lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
    }
    if (emoji_label_ != nullptr) {
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
    emotion_uses_image_ = true;
    return true;
}

void Es3c28pDisplay::RefreshVolumeUi(int volume, bool force_slider) {
    DisplayLockGuard lock(this);
    volume = std::clamp(volume, 0, 100);

    const char* icon = volume == 0 ? MATERIAL_SYMBOLS_VOLUME_OFF : MATERIAL_SYMBOLS_VOLUME_UP;
    if (volume_button_icon_ != nullptr) {
        lv_label_set_text(volume_button_icon_, icon);
    }
    if (mute_button_icon_ != nullptr) {
        lv_label_set_text(mute_button_icon_, icon);
    }
    if (volume_percent_label_ != nullptr) {
        char text[8];
        std::snprintf(text, sizeof(text), "%d%%", volume);
        lv_label_set_text(volume_percent_label_, text);
    }
    if (volume_slider_ != nullptr && (force_slider || !lv_slider_is_dragged(volume_slider_))) {
        updating_volume_slider_ = true;
        lv_slider_set_value(volume_slider_, volume, LV_ANIM_OFF);
        updating_volume_slider_ = false;
    }
    last_shown_volume_.store(volume);
}

void Es3c28pDisplay::UpdateVolumePercentLabel(int volume) {
    DisplayLockGuard lock(this);
    if (volume_percent_label_ != nullptr) {
        char text[8];
        std::snprintf(text, sizeof(text), "%d%%", volume);
        lv_label_set_text(volume_percent_label_, text);
    }
}

void Es3c28pDisplay::SyncVolumeFromCodec() {
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return;
    }
    int volume = std::clamp(codec->output_volume(), 0, 100);
    if (volume > 0) {
        last_nonzero_volume_.store(volume);
    }
    if (volume == last_shown_volume_.load()) {
        return;
    }
    {
        DisplayLockGuard lock(this);
        if (volume_slider_ != nullptr && lv_slider_is_dragged(volume_slider_)) {
            return;
        }
        RefreshVolumeUi(volume, false);
    }
    ESP_LOGI(TAG, "Volume synced from codec: %d%%", volume);
}

void Es3c28pDisplay::SetVolumePanelVisible(bool visible) {
    if (volume_panel_ == nullptr) {
        return;
    }
    {
        DisplayLockGuard lock(this);
        if (visible) {
            if (player_panel_ != nullptr && !lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(player_panel_, LV_OBJ_FLAG_HIDDEN);
            }
            lv_obj_remove_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(volume_panel_);
        } else {
            lv_obj_add_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    ESP_LOGI(TAG, "Volume panel %s", visible ? "opened" : "closed");
    UpdateWeatherVisibility();

    if (visible) {
        int volume = last_shown_volume_.load();
        if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
            volume = std::clamp(codec->output_volume(), 0, 100);
        }
        RefreshVolumeUi(volume, true);
    }
}

void Es3c28pDisplay::ToggleVolumePanel() {
    if (volume_panel_ == nullptr) {
        return;
    }
    SetVolumePanelVisible(lv_obj_has_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN));
}

void Es3c28pDisplay::ApplyPendingVolume() {
    int volume = pending_volume_;
    if (volume < 0) {
        return;
    }
    pending_volume_ = -1;
    volume = std::clamp(volume, 0, 100);
    last_volume_apply_us_ = esp_timer_get_time();

    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr && codec->output_volume() != volume) {
        codec->SetOutputVolume(volume);
        ESP_LOGI(TAG, "Volume slider set %d%%", volume);
    }
    if (volume > 0) {
        last_nonzero_volume_.store(volume);
    }
    RefreshVolumeUi(volume, false);
}

void Es3c28pDisplay::CancelPendingTap() {
    pending_tap_seq_.store(0);
    if (single_tap_timer_ != nullptr && esp_timer_is_active(single_tap_timer_)) {
        esp_timer_stop(single_tap_timer_);
    }
}

void Es3c28pDisplay::ToggleBacklight() {
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight == nullptr) {
        ESP_LOGW(TAG, "Double tap ignored: no backlight");
        return;
    }

    if (!backlight_off_.load()) {
        int saved = 0;
        {
            Settings settings("display", false);
            saved = settings.GetInt("brightness", -1);
        }
        if (saved <= 0 || saved > 100) {
            saved = backlight->brightness();
        }
        if (saved <= 0 || saved > 100) {
            saved = kDefaultBrightness;
        }
        backlight_saved_.store(static_cast<uint8_t>(saved));
        backlight_off_.store(true);
        backlight_off_at_us_.store(esp_timer_get_time());
        backlight->SetBrightness(0);  // non-permanent: NVS keeps the saved value
        ESP_LOGI(TAG, "Backlight off (saved brightness %d%%)", saved);
    } else {
        int saved = backlight_saved_.load();
        backlight_off_.store(false);
        backlight->SetBrightness(static_cast<uint8_t>(saved));
        ESP_LOGI(TAG, "Backlight restored to %d%%", saved);
    }
}

bool Es3c28pDisplay::IsPointInObj(const lv_obj_t* obj, const lv_point_t& point, int extra) {
    if (obj == nullptr || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return false;
    }
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    return point.x >= area.x1 - extra && point.x <= area.x2 + extra && point.y >= area.y1 - extra &&
           point.y <= area.y2 + extra;
}

bool Es3c28pDisplay::IsPointInVolumeUi(const lv_point_t& point) const {
    if (IsPointInObj(volume_button_, point, 10)) {
        return true;
    }
    if (IsPointInObj(player_button_, point, 8)) {
        return true;
    }
    if (IsPointInObj(volume_panel_, point, 0)) {
        return true;
    }
    return IsPointInObj(player_panel_, point, 0);
}

void Es3c28pDisplay::HandleShortClick(lv_indev_t* indev) {
    if (indev == nullptr) {
        return;
    }

    lv_point_t point;
    lv_indev_get_point(indev, &point);

    // Taps on the volume button/panel belong to those widgets, never to the
    // chat tap recognizer.
    if (IsPointInVolumeUi(point)) {
        if (player_panel_ != nullptr && !lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN)) {
            NotePlayerPanelActivity();
        }
        CancelPendingTap();
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (now_us < suppress_taps_until_us_) {
        lv_indev_stop_processing(indev);
        return;
    }

    // A tap outside an open panel dismisses it without toggling chat or
    // backlight; ignore a quick follow-up tap so a double tap on the backdrop
    // cannot leak into the chat recognizer.
    if (volume_panel_ != nullptr && !lv_obj_has_flag(volume_panel_, LV_OBJ_FLAG_HIDDEN)) {
        SetVolumePanelVisible(false);
        suppress_taps_until_us_ = now_us + kTapSuppressAfterPanelCloseUs;
        ESP_LOGI(TAG, "Tap outside volume panel: panel closed");
        lv_indev_stop_processing(indev);
        return;
    }
    if (player_panel_ != nullptr && !lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN)) {
        SetPlayerPanelVisible(false);
        suppress_taps_until_us_ = now_us + kTapSuppressAfterPanelCloseUs;
        ESP_LOGI(TAG, "Tap outside player panel: panel closed");
        lv_indev_stop_processing(indev);
        return;
    }

    ESP_LOGI(TAG, "Tap at (%d, %d)", static_cast<int>(point.x), static_cast<int>(point.y));
    // Consume the short click so no widget underneath reacts to it.
    lv_indev_stop_processing(indev);

    if (pending_tap_seq_.exchange(0) != 0) {
        if (single_tap_timer_ != nullptr) {
            esp_timer_stop(single_tap_timer_);
        }
        ESP_LOGI(TAG, "Double tap recognized");
        ToggleBacklight();
        return;
    }

    // First tap: wait for the double-tap window before toggling the chat.
    pending_tap_seq_.store(next_tap_seq_);
    if (++next_tap_seq_ == 0) {
        next_tap_seq_ = 1;
    }
    if (single_tap_timer_ != nullptr) {
        esp_err_t err = esp_timer_start_once(single_tap_timer_, kTapDoubleWindowMs * 1000);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to start single tap timer: %s", esp_err_to_name(err));
            if (pending_tap_seq_.exchange(0) != 0) {
                ESP_LOGI(TAG, "Single tap: toggling chat state");
                Application::GetInstance().ToggleChatState();
            }
        }
    } else if (pending_tap_seq_.exchange(0) != 0) {
        ESP_LOGI(TAG, "Single tap: toggling chat state");
        Application::GetInstance().ToggleChatState();
    }
}

void Es3c28pDisplay::SingleTapTimerCallback(void* arg) {
    auto* self = static_cast<Es3c28pDisplay*>(arg);
    if (self == nullptr) {
        return;
    }
    if (self->pending_tap_seq_.exchange(0) == 0) {
        return;
    }
    ESP_LOGI(TAG, "Single tap: toggling chat state");
    // ToggleChatState only sets an event bit, so the timer task may call it.
    Application::GetInstance().ToggleChatState();
}

void Es3c28pDisplay::OnShortClick(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->HandleShortClick(self->touch_indev_);
}

void Es3c28pDisplay::OnClickConsume(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr || self->touch_indev_ == nullptr) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(self->touch_indev_, &point);
    // Let clicks inside the volume UI reach their widgets; swallow all others.
    if (self->IsPointInVolumeUi(point)) {
        return;
    }
    lv_indev_stop_processing(self->touch_indev_);
}

void Es3c28pDisplay::OnVolumeButtonClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->CancelPendingTap();
    self->ToggleVolumePanel();
}

void Es3c28pDisplay::OnVolumeCloseClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->SetVolumePanelVisible(false);
}

void Es3c28pDisplay::OnMuteClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return;
    }
    int current = std::clamp(codec->output_volume(), 0, 100);
    int target = 0;
    if (current > 0) {
        self->last_nonzero_volume_.store(current);
        target = 0;
    } else {
        int saved = self->last_nonzero_volume_.load();
        target = saved > 0 ? saved : kDefaultVolume;
    }
    codec->SetOutputVolume(target);
    self->pending_volume_ = -1;
    self->last_volume_apply_us_ = esp_timer_get_time();
    if (target > 0) {
        self->last_nonzero_volume_.store(target);
    }
    self->RefreshVolumeUi(target, true);
    ESP_LOGI(TAG, "Mute button: %s (volume=%d)", target == 0 ? "muted" : "unmuted", target);
}

void Es3c28pDisplay::OnVolumeSliderValueChanged(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr || self->volume_slider_ == nullptr || self->updating_volume_slider_) {
        return;
    }
    int volume = std::clamp(static_cast<int>(lv_slider_get_value(self->volume_slider_)), 0, 100);
    self->pending_volume_ = volume;
    self->UpdateVolumePercentLabel(volume);

    // Dragging fires VALUE_CHANGED for every pixel step. Applying the volume
    // calls the codec and persists it to NVS, so throttle intermediate updates
    // and always flush the final value on release.
    const int64_t now_us = esp_timer_get_time();
    if (volume == 0 || volume == 100 || self->last_volume_apply_us_ == 0 ||
        now_us - self->last_volume_apply_us_ >= kVolumeApplyIntervalUs) {
        self->ApplyPendingVolume();
    }
}

void Es3c28pDisplay::OnVolumeSliderReleased(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->ApplyPendingVolume();
}

void Es3c28pDisplay::OnPlayerButtonClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->CancelPendingTap();
    self->TogglePlayerPanel();
}

void Es3c28pDisplay::OnPlayerCloseClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->SetPlayerPanelVisible(false);
}

void Es3c28pDisplay::OnPlayerPlayPauseClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->CancelPendingTap();
    self->NotePlayerPanelActivity();
    ESP_LOGI(TAG, "Player play/pause clicked");
    if (self->player_on_toggle_pause_) {
        self->player_on_toggle_pause_();
    }
}

void Es3c28pDisplay::OnPlayerStopClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->CancelPendingTap();
    self->NotePlayerPanelActivity();
    ESP_LOGI(TAG, "Player stop clicked");
    if (self->player_on_stop_) {
        self->player_on_stop_();
    }
}

void Es3c28pDisplay::OnPlayerNextClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->CancelPendingTap();
    self->NotePlayerPanelActivity();
    ESP_LOGI(TAG, "Player next clicked");
    if (self->player_on_next_) {
        self->player_on_next_();
    }
}

void Es3c28pDisplay::OnPlayerModeClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    self->CancelPendingTap();
    self->NotePlayerPanelActivity();
    ESP_LOGI(TAG, "Player mode clicked");
    if (self->player_on_cycle_mode_) {
        self->player_on_cycle_mode_();
    }
}

void Es3c28pDisplay::OnIndevPressed(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr || self->player_panel_ == nullptr ||
        lv_obj_has_flag(self->player_panel_, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    self->NotePlayerPanelActivity();
}

void Es3c28pDisplay::OnPlayerTrackClicked(lv_event_t* event) {
    auto* self = static_cast<Es3c28pDisplay*>(lv_event_get_user_data(event));
    if (self == nullptr) {
        return;
    }
    lv_obj_t* row = static_cast<lv_obj_t*>(lv_event_get_target(event));
    size_t index = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row));
    if (index >= self->player_tracks_.size()) {
        return;
    }
    self->CancelPendingTap();
    self->NotePlayerPanelActivity();
    if (self->player_on_play_file_) {
        self->player_on_play_file_(self->player_tracks_[index]);
    }
}

void Es3c28pDisplay::UpdateStatusBar(bool update_all) {
    LvglDisplay::UpdateStatusBar(update_all);

    const bool startup_state = IsStartupUiState();
    {
        // The network icon appears after SetupUI(); keep the temperature label
        // anchored to its right edge as the icon text changes. The +4 px y
        // offset cancels the network icon's own 4 px upward shift, so the
        // temperature text stays at its original height.
        DisplayLockGuard lock(this);
        if (temperature_label_ != nullptr && network_label_ != nullptr) {
            lv_obj_align_to(temperature_label_, network_label_, LV_ALIGN_OUT_RIGHT_MID, 5, 4);
        }
        // Keep the top-bar status slot free during startup UI states (the
        // notification timer in the base class unhides status_label_ when a
        // notification expires) and hide the startup message outside them.
        if (startup_state) {
            if (status_label_ != nullptr && !lv_obj_has_flag(status_label_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (status_message_label_ != nullptr &&
                   !lv_obj_has_flag(status_message_label_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(status_message_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // Auto-hide the player panel after 2 minutes without interaction so the
    // idle screen (weather forecast) is visible again; playback continues.
    bool hide_player_panel = false;
    if (player_panel_ != nullptr && !lv_obj_has_flag(player_panel_, LV_OBJ_FLAG_HIDDEN) &&
        Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
        int64_t last = player_panel_last_activity_us_.load();
        if (last == 0 || esp_timer_get_time() - last >= kPlayerPanelIdleTimeoutUs) {
            hide_player_panel = true;
        }
    }
    if (hide_player_panel) {
        ESP_LOGI(TAG, "Player panel auto-hidden after inactivity");
        SetPlayerPanelVisible(false);
    }

    // Pick up volume changes made by voice/MCP tools, and keep the top-bar
    // volume button in sync with the mute state.
    SyncVolumeFromCodec();
    UpdateWeatherVisibility();

    // If the backlight was changed externally (e.g. self.screen.set_brightness)
    // while our double-tap toggle considered it off, drop the stale off state.
    auto* backlight = Board::GetInstance().GetBacklight();
    if (backlight != nullptr && backlight_off_.load() &&
        esp_timer_get_time() - backlight_off_at_us_.load() > kBacklightOffSettleUs &&
        backlight->brightness() > 0) {
        backlight_off_.store(false);
        backlight_saved_.store(backlight->brightness());
        ESP_LOGI(TAG, "Backlight changed externally (brightness=%d%%)", backlight->brightness());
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
