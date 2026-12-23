#include "weather_service.h"

#include "board.h"
#include "settings.h"

#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <sys/time.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#define TAG "WeatherService"

namespace {
constexpr uint32_t kConnectedBit = BIT0;
constexpr uint32_t kDisconnectedBit = BIT1;
constexpr size_t kMaxResponseBytes = 16 * 1024;

// Saint Petersburg (59.9343 N, 30.3351 E), Europe/Moscow, metric units.
constexpr const char* kWeatherUrl =
    "https://api.open-meteo.com/v1/forecast"
    "?latitude=59.9343&longitude=30.3351"
    "&current=temperature_2m,apparent_temperature,weather_code,wind_speed_10m,wind_direction_10m"
    "&daily=temperature_2m_min,temperature_2m_max"
    "&wind_speed_unit=ms&timezone=Europe%2FMoscow&forecast_days=1";

constexpr const char* kSettingsNamespace = "weather";
}  // namespace

WeatherService::WeatherService() { LoadCache(); }

WeatherService::~WeatherService() {
    // The board and its service live for the whole firmware lifetime.
}

void WeatherService::Start(Callback callback) {
    if (started_) {
        return;
    }
    callback_ = std::move(callback);

    EventGroupHandle_t group = xEventGroupCreate();
    if (group == nullptr) {
        ESP_LOGE(TAG, "Failed to create weather event group");
        return;
    }
    event_group_ = group;

    BaseType_t ok = xTaskCreate(TaskEntry, "weather", 8192, this, 2, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create weather task");
        vEventGroupDelete(group);
        event_group_ = nullptr;
        return;
    }
    started_ = true;

    // Publish the NVS cache (or the "loading" state) right away.
    Publish();
}

void WeatherService::TaskEntry(void* arg) {
    auto* self = static_cast<WeatherService*>(arg);
    self->Run();
    vTaskDelete(nullptr);
}

void WeatherService::OnNetworkConnected() {
    if (event_group_ == nullptr) {
        return;
    }
    online_.store(true);
    xEventGroupSetBits(static_cast<EventGroupHandle_t>(event_group_), kConnectedBit);
}

void WeatherService::OnNetworkDisconnected() {
    if (event_group_ == nullptr) {
        return;
    }
    online_.store(false);
    ESP_LOGI(TAG, "Network disconnected, marking cached weather stale");
    xEventGroupSetBits(static_cast<EventGroupHandle_t>(event_group_), kDisconnectedBit);
}

bool WeatherService::MarkStale() {
    if (data_.stale) {
        return false;
    }
    data_.stale = true;
    return true;
}

void WeatherService::Publish() {
    if (callback_) {
        callback_(data_);
    }
}

void WeatherService::Run() {
    auto group = static_cast<EventGroupHandle_t>(event_group_);
    TickType_t wait_ticks = portMAX_DELAY;
    uint32_t retry_delay_ms = kInitialRetryMs;
    bool time_wait_logged = false;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(group, kConnectedBit | kDisconnectedBit, pdTRUE,
                                               pdFALSE, wait_ticks);

        bool fetch_now = false;
        if (bits & kDisconnectedBit) {
            online_.store(false);
            if (MarkStale()) {
                Publish();
            }
        }
        if (bits & kConnectedBit) {
            online_.store(true);
            retry_delay_ms = kInitialRetryMs;
            fetch_now = true;
        }
        if (bits == 0) {
            // Timed wait expired: periodic refresh while online.
            fetch_now = online_.load();
        }

        if (fetch_now && online_.load()) {
            time_t now = time(nullptr);
            if (static_cast<int64_t>(now) < kMinValidEpoch) {
                // HTTPS certificate validation needs the server time synced by
                // the OTA/config request; wait for it instead of failing the
                // fetch and backing off for a minute.
                if (!time_wait_logged) {
                    ESP_LOGI(TAG, "Waiting for system time sync before weather request");
                    time_wait_logged = true;
                }
                wait_ticks = pdMS_TO_TICKS(kTimeWaitMs);
                continue;
            }
            time_wait_logged = false;

            WeatherInfo fresh;
            if (Fetch(fresh)) {
                fresh.valid = true;
                fresh.stale = false;
                fresh.updated_at = static_cast<int64_t>(now);
                data_ = fresh;
                SaveCache(fresh);
                Publish();
                retry_delay_ms = kInitialRetryMs;
                wait_ticks = pdMS_TO_TICKS(kRefreshIntervalMs);
            } else {
                if (MarkStale()) {
                    Publish();
                }
                wait_ticks = pdMS_TO_TICKS(retry_delay_ms);
                ESP_LOGW(TAG, "Weather request failed, retrying in %u s",
                         static_cast<unsigned>(retry_delay_ms / 1000));
                retry_delay_ms = std::min<uint32_t>(retry_delay_ms * 2, kMaxRetryMs);
            }
        } else if (!online_.load()) {
            wait_ticks = portMAX_DELAY;
        } else {
            wait_ticks = portMAX_DELAY;
        }
    }
}

bool WeatherService::Fetch(WeatherInfo& out) {
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGW(TAG, "Weather request skipped: no network");
        return false;
    }

    auto http = network->CreateHttp(kHttpConnectId);
    if (!http) {
        ESP_LOGW(TAG, "Weather request skipped: HTTP client unavailable");
        return false;
    }
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Accept", "application/json");

    if (auto opened = http->Open("GET", kWeatherUrl); !opened) {
        ESP_LOGW(TAG, "Weather open failed: %s", opened.error().ToString().c_str());
        return false;
    }

    auto status = http->GetStatusCode();
    if (!status) {
        ESP_LOGW(TAG, "Weather status failed: %s", status.error().ToString().c_str());
        http->Close();
        return false;
    }
    if (*status != 200) {
        ESP_LOGW(TAG, "Weather request returned HTTP %d", *status);
        http->Close();
        return false;
    }

    std::string body = http->ReadAll();
    http->Close();
    if (body.empty() || body.size() > kMaxResponseBytes) {
        ESP_LOGW(TAG, "Weather response has unexpected size: %u",
                 static_cast<unsigned>(body.size()));
        return false;
    }

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "Weather response is not valid JSON");
        return false;
    }

    bool ok = false;
    do {
        cJSON* current = cJSON_GetObjectItem(root, "current");
        cJSON* daily = cJSON_GetObjectItem(root, "daily");
        if (!cJSON_IsObject(current) || !cJSON_IsObject(daily)) {
            break;
        }

        cJSON* temp = cJSON_GetObjectItem(current, "temperature_2m");
        cJSON* feels = cJSON_GetObjectItem(current, "apparent_temperature");
        cJSON* code = cJSON_GetObjectItem(current, "weather_code");
        cJSON* wind = cJSON_GetObjectItem(current, "wind_speed_10m");
        cJSON* wind_dir = cJSON_GetObjectItem(current, "wind_direction_10m");
        cJSON* min_arr = cJSON_GetObjectItem(daily, "temperature_2m_min");
        cJSON* max_arr = cJSON_GetObjectItem(daily, "temperature_2m_max");
        cJSON* min0 = cJSON_IsArray(min_arr) ? cJSON_GetArrayItem(min_arr, 0) : nullptr;
        cJSON* max0 = cJSON_IsArray(max_arr) ? cJSON_GetArrayItem(max_arr, 0) : nullptr;
        if (!cJSON_IsNumber(temp) || !cJSON_IsNumber(feels) || !cJSON_IsNumber(code) ||
            !cJSON_IsNumber(min0) || !cJSON_IsNumber(max0)) {
            break;
        }

        int temperature = static_cast<int>(std::lround(temp->valuedouble));
        int apparent = static_cast<int>(std::lround(feels->valuedouble));
        int weather_code = static_cast<int>(std::lround(code->valuedouble));
        int min_temp = static_cast<int>(std::lround(min0->valuedouble));
        int max_temp = static_cast<int>(std::lround(max0->valuedouble));

        if (temperature < -80 || temperature > 60 || apparent < -90 || apparent > 70 ||
            min_temp < -100 || max_temp > 70 || weather_code < 0 || weather_code > 99) {
            break;
        }

        out = WeatherInfo{};
        out.temperature_c = temperature;
        out.apparent_c = apparent;
        out.weather_code = weather_code;
        out.min_c = min_temp;
        out.max_c = max_temp;
        if (cJSON_IsNumber(wind)) {
            float wind_ms = static_cast<float>(wind->valuedouble);
            if (wind_ms >= 0.0f && wind_ms <= 120.0f) {
                out.has_wind = true;
                out.wind_ms = wind_ms;
            }
        }
        if (cJSON_IsNumber(wind_dir)) {
            int wind_direction = static_cast<int>(std::lround(wind_dir->valuedouble));
            if (wind_direction >= 0 && wind_direction <= 360) {
                out.has_wind_direction = true;
                out.wind_direction_deg = wind_direction % 360;
            }
        }
        ok = true;
    } while (false);

    cJSON_Delete(root);
    if (!ok) {
        ESP_LOGW(TAG, "Weather response has unexpected fields");
        return false;
    }

    if (out.has_wind) {
        ESP_LOGI(
            TAG, "Weather updated: %d°C (feels %d°C), %s, wind %.1f m/s %s (%d°), min %d° max %d°",
            out.temperature_c, out.apparent_c, DescriptionForCode(out.weather_code), out.wind_ms,
            out.has_wind_direction ? DirectionForDegrees(out.wind_direction_deg) : "?",
            out.has_wind_direction ? out.wind_direction_deg : -1, out.min_c, out.max_c);
    } else {
        ESP_LOGI(TAG, "Weather updated: %d°C (feels %d°C), %s, wind n/a, min %d° max %d°",
                 out.temperature_c, out.apparent_c, DescriptionForCode(out.weather_code), out.min_c,
                 out.max_c);
    }
    return true;
}

void WeatherService::LoadCache() {
    Settings settings(kSettingsNamespace, false);
    int64_t updated = settings.GetInt("updated", 0);
    int code = settings.GetInt("code", -1);
    if (updated <= 0 || code < 0 || code > 99) {
        return;
    }
    data_.valid = true;
    data_.stale = false;
    data_.temperature_c = settings.GetInt("temp", 0);
    data_.apparent_c = settings.GetInt("feel", 0);
    data_.min_c = settings.GetInt("tmin", 0);
    data_.max_c = settings.GetInt("tmax", 0);
    int wind_x10 = settings.GetInt("wind", -1);
    if (wind_x10 >= 0) {
        data_.has_wind = true;
        data_.wind_ms = static_cast<float>(wind_x10) / 10.0f;
    }
    int wind_dir = settings.GetInt("wdir", -1);
    if (wind_dir >= 0 && wind_dir <= 360) {
        data_.has_wind_direction = true;
        data_.wind_direction_deg = wind_dir % 360;
    }
    data_.weather_code = code;
    data_.updated_at = updated;
    ESP_LOGI(TAG, "Loaded cached weather: %d°C, code %d, wind %.1f m/s %s (%d°)",
             data_.temperature_c, code, data_.has_wind ? data_.wind_ms : -1.0f,
             data_.has_wind_direction ? DirectionForDegrees(data_.wind_direction_deg) : "?",
             data_.has_wind_direction ? data_.wind_direction_deg : -1);
}

void WeatherService::SaveCache(const WeatherInfo& info) {
    Settings settings(kSettingsNamespace, true);
    settings.SetInt("temp", info.temperature_c);
    settings.SetInt("feel", info.apparent_c);
    settings.SetInt("tmin", info.min_c);
    settings.SetInt("tmax", info.max_c);
    settings.SetInt("wind",
                    info.has_wind ? static_cast<int>(std::lround(info.wind_ms * 10.0f)) : -1);
    settings.SetInt("wdir", info.has_wind_direction ? info.wind_direction_deg : -1);
    settings.SetInt("code", info.weather_code);
    settings.SetInt("updated", static_cast<int32_t>(info.updated_at));
}

const char* WeatherService::DescriptionForCode(int code) {
    switch (code) {
        case 0:
            return "clear";
        case 1:
            return "mostly clear";
        case 2:
            return "partly cloudy";
        case 3:
            return "overcast";
        case 45:
        case 48:
            return "fog";
        case 51:
        case 53:
        case 55:
            return "drizzle";
        case 56:
        case 57:
            return "ice drizzle";
        case 61:
        case 63:
        case 65:
            return "rain";
        case 66:
        case 67:
            return "freezing rain";
        case 71:
        case 73:
        case 75:
        case 77:
            return "snow";
        case 80:
        case 81:
        case 82:
            return "rain showers";
        case 85:
        case 86:
            return "snow showers";
        case 95:
            return "thunderstorm";
        case 96:
        case 99:
            return "hail storm";
        default:
            return "unknown";
    }
}

const char* WeatherService::DirectionForDegrees(int degrees) {
    static const char* kDirections[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    int normalized = ((degrees % 360) + 360) % 360;
    int index = ((normalized + 22) / 45) % 8;
    return kDirections[index];
}

WeatherIcon WeatherService::IconForCode(int code) {
    switch (code) {
        case 0:
        case 1:
            return WeatherIcon::Clear;
        case 2:
            return WeatherIcon::PartlyCloudy;
        case 3:
            return WeatherIcon::Cloudy;
        case 45:
        case 48:
            return WeatherIcon::Fog;
        case 51:
        case 53:
        case 55:
        case 56:
        case 57:
        case 61:
        case 63:
        case 65:
        case 66:
        case 67:
        case 80:
        case 81:
        case 82:
            return WeatherIcon::Rain;
        case 71:
        case 73:
        case 75:
        case 77:
        case 85:
        case 86:
            return WeatherIcon::Snow;
        case 95:
        case 96:
        case 99:
            return WeatherIcon::Thunder;
        default:
            return WeatherIcon::Unknown;
    }
}
