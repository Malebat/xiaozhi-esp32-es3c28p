#ifndef ES3C28P_WEATHER_SERVICE_H
#define ES3C28P_WEATHER_SERVICE_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

struct WeatherInfo {
    bool valid = false;
    bool stale = false;  // last fetch failed or the network is disconnected
    int temperature_c = 0;
    int apparent_c = 0;
    int min_c = 0;
    int max_c = 0;
    bool has_wind = false;
    float wind_ms = 0.0f;
    bool has_wind_direction = false;
    int wind_direction_deg = 0;
    int weather_code = -1;
    int64_t updated_at = 0;
};

enum class WeatherIcon {
    Unknown,
    Clear,
    PartlyCloudy,
    Cloudy,
    Fog,
    Rain,
    Snow,
    Thunder,
};

// Background weather client for Saint Petersburg using Open-Meteo.
// Network events only wake the worker task; HTTP/TLS never runs on the LVGL,
// application or Wi-Fi event task.
class WeatherService {
public:
    using Callback = std::function<void(const WeatherInfo&)>;

    WeatherService();
    ~WeatherService();
    WeatherService(const WeatherService&) = delete;
    WeatherService& operator=(const WeatherService&) = delete;

    // Registers the update callback, loads the cached values and starts the
    // worker task. Call once before the board's StartNetwork().
    void Start(Callback callback);

    void OnNetworkConnected();
    void OnNetworkDisconnected();

    static const char* DescriptionForCode(int code);
    static WeatherIcon IconForCode(int code);
    static const char* DirectionForDegrees(int degrees);

private:
    static constexpr int kHttpConnectId = 2;
    static constexpr int kHttpTimeoutMs = 10000;
    static constexpr uint32_t kRefreshIntervalMs = 15 * 60 * 1000;
    static constexpr uint32_t kInitialRetryMs = 60 * 1000;
    static constexpr uint32_t kMaxRetryMs = 5 * 60 * 1000;
    static constexpr uint32_t kTimeWaitMs = 5000;
    static constexpr int64_t kMinValidEpoch = 1700000000;  // late 2023

    void Run();
    static void TaskEntry(void* arg);
    bool Fetch(WeatherInfo& out);
    bool MarkStale();
    void Publish();
    void LoadCache();
    void SaveCache(const WeatherInfo& info);

    Callback callback_;
    WeatherInfo data_;
    void* event_group_ = nullptr;
    std::atomic<bool> online_{false};
    bool started_ = false;
};

#endif  // ES3C28P_WEATHER_SERVICE_H
