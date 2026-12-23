#ifndef _ES3C28P_DISPLAY_H_
#define _ES3C28P_DISPLAY_H_

#include "display/lcd_display.h"
#include "weather_service.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct PlayerUiStatus {
    bool playing = false;
    bool paused = false;
    bool error = false;
    std::string track;
    std::string message;
    std::string mode_label;
    uint32_t position_ms = 0;
    uint32_t duration_ms = 0;
};

class Es3c28pDisplay : public SpiLcdDisplay {
public:
    using SpiLcdDisplay::SpiLcdDisplay;

    void SetupUI() override;
    void UpdateStatusBar(bool update_all = false) override;
    void SetStatus(const char* status) override;
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void SetTheme(Theme* theme) override;
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void RemoveChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    void SetWeatherInfo(const WeatherInfo& info);

    void SetPlayerTracks(const std::vector<std::string>& tracks);
    void SetPlayerStatus(const PlayerUiStatus& status);
    void SetPlayerCallbacks(std::function<void()> on_toggle_pause, std::function<void()> on_stop,
                            std::function<void()> on_next, std::function<void()> on_cycle_mode,
                            std::function<void()> on_refresh,
                            std::function<void(const std::string&)> on_play_file);

private:
    static constexpr int kTapDoubleWindowMs = 350;

    lv_obj_t* battery_percent_label_ = nullptr;
    lv_obj_t* temperature_label_ = nullptr;
    lv_obj_t* status_message_label_ = nullptr;

    // Idle-screen weather widget.
    lv_obj_t* weather_box_ = nullptr;
    lv_obj_t* weather_icon_ = nullptr;
    lv_obj_t* weather_icon_sun_ = nullptr;
    lv_obj_t* weather_icon_cloud_ = nullptr;
    lv_obj_t* weather_icon_rain_ = nullptr;
    lv_obj_t* weather_icon_snow_ = nullptr;
    lv_obj_t* weather_icon_fog_ = nullptr;
    lv_obj_t* weather_icon_bolt_ = nullptr;
    lv_obj_t* weather_temp_label_ = nullptr;
    lv_obj_t* weather_desc_label_ = nullptr;
    lv_obj_t* weather_feels_label_ = nullptr;
    lv_obj_t* weather_range_label_ = nullptr;
    WeatherInfo weather_info_;

    // microSD audio player button and modal panel.
    lv_obj_t* player_button_ = nullptr;
    lv_obj_t* player_button_icon_ = nullptr;
    lv_obj_t* player_panel_ = nullptr;
    lv_obj_t* player_title_label_ = nullptr;
    lv_obj_t* player_time_label_ = nullptr;
    lv_obj_t* player_state_label_ = nullptr;
    lv_obj_t* player_list_ = nullptr;
    lv_obj_t* player_play_button_ = nullptr;
    lv_obj_t* player_play_icon_ = nullptr;
    lv_obj_t* player_stop_button_ = nullptr;
    lv_obj_t* player_stop_icon_ = nullptr;
    lv_obj_t* player_next_button_ = nullptr;
    lv_obj_t* player_next_icon_ = nullptr;
    lv_obj_t* player_mode_button_ = nullptr;
    lv_obj_t* player_mode_label_ = nullptr;
    lv_obj_t* player_close_button_ = nullptr;
    lv_obj_t* player_close_icon_ = nullptr;
    std::vector<std::string> player_tracks_;
    PlayerUiStatus player_status_;
    std::function<void()> player_on_toggle_pause_;
    std::function<void()> player_on_stop_;
    std::function<void()> player_on_next_;
    std::function<void()> player_on_cycle_mode_;
    std::function<void()> player_on_refresh_;
    std::function<void(const std::string&)> player_on_play_file_;
    std::atomic<int64_t> player_panel_last_activity_us_{0};
    static constexpr int64_t kPlayerPanelIdleTimeoutUs = 120LL * 1000 * 1000;
    int64_t last_telemetry_update_us_ = 0;

    // Top-bar volume button and the volume panel it toggles.
    lv_obj_t* volume_button_ = nullptr;
    lv_obj_t* volume_button_icon_ = nullptr;
    lv_obj_t* volume_panel_ = nullptr;
    lv_obj_t* volume_percent_label_ = nullptr;
    lv_obj_t* mute_button_ = nullptr;
    lv_obj_t* mute_button_icon_ = nullptr;
    lv_obj_t* volume_close_button_ = nullptr;
    lv_obj_t* volume_close_icon_ = nullptr;
    lv_obj_t* volume_slider_ = nullptr;
    std::atomic<int> last_shown_volume_{-1};
    std::atomic<int> last_nonzero_volume_{70};
    bool updating_volume_slider_ = false;
    int pending_volume_ = -1;
    int64_t last_volume_apply_us_ = 0;

    // Double tap backlight toggle. Brightness changes made here are intentionally
    // non-permanent so the value persisted by voice/MCP (or the default) survives.
    std::atomic<bool> backlight_off_{false};
    std::atomic<uint8_t> backlight_saved_{75};
    std::atomic<int64_t> backlight_off_at_us_{0};

    // Single/double tap recognition.
    lv_indev_t* touch_indev_ = nullptr;
    esp_timer_handle_t single_tap_timer_ = nullptr;
    std::atomic<uint32_t> pending_tap_seq_{0};
    uint32_t next_tap_seq_ = 1;
    int64_t suppress_taps_until_us_ = 0;

    void CreateVolumeUi();
    void CreatePlayerUi();
    void CreateWeatherUi();
    void ApplyThemeToWeatherUi();
    void ApplyThemeToPlayerUi();
    void UpdatePlayerPanel();
    void RebuildPlayerList();
    void SetPlayerPanelVisible(bool visible);
    void TogglePlayerPanel();
    void NotePlayerPanelActivity();
    void UpdateWeatherLabels();
    void UpdateWeatherVisibility();
    void ShowWeatherIcon(WeatherIcon icon, bool valid);
    void PositionBelowTopBar(lv_obj_t* label);
    void ApplyThemeToVolumeUi();
    void RefreshVolumeUi(int volume, bool force_slider);
    void SyncVolumeFromCodec();
    void UpdateVolumePercentLabel(int volume);
    void SetVolumePanelVisible(bool visible);
    void ToggleVolumePanel();
    void ApplyPendingVolume();
    void CancelPendingTap();
    void ToggleBacklight();
    void HandleShortClick(lv_indev_t* indev);
    bool IsPointInVolumeUi(const lv_point_t& point) const;
    static bool IsPointInObj(const lv_obj_t* obj, const lv_point_t& point, int extra);

    static void SingleTapTimerCallback(void* arg);
    static void OnShortClick(lv_event_t* event);
    static void OnClickConsume(lv_event_t* event);
    static void OnVolumeButtonClicked(lv_event_t* event);
    static void OnVolumeCloseClicked(lv_event_t* event);
    static void OnMuteClicked(lv_event_t* event);
    static void OnVolumeSliderValueChanged(lv_event_t* event);
    static void OnVolumeSliderReleased(lv_event_t* event);
    static void OnPlayerButtonClicked(lv_event_t* event);
    static void OnPlayerCloseClicked(lv_event_t* event);
    static void OnPlayerPlayPauseClicked(lv_event_t* event);
    static void OnPlayerStopClicked(lv_event_t* event);
    static void OnPlayerNextClicked(lv_event_t* event);
    static void OnPlayerModeClicked(lv_event_t* event);
    static void OnPlayerTrackClicked(lv_event_t* event);
    static void OnIndevPressed(lv_event_t* event);
};

#endif  // _ES3C28P_DISPLAY_H_
