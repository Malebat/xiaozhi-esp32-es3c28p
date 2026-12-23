#include "news_service.h"

#include "board.h"

#include <esp_err.h>
#include <esp_log.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <sys/time.h>
#include <time.h>

#include <algorithm>

#define TAG "NewsService"

namespace {
constexpr uint32_t kConnectedBit = BIT0;
constexpr uint32_t kDisconnectedBit = BIT1;
constexpr uint32_t kRefreshBit = BIT2;
constexpr const char* kNewsUrl = "https://st-pb.ru/ainews.php";
}  // namespace

NewsService::NewsService() = default;

NewsService::~NewsService() {
    // The board and its service live for the whole firmware lifetime.
}

void NewsService::Start() {
    if (started_) {
        return;
    }
    EventGroupHandle_t group = xEventGroupCreate();
    if (group == nullptr) {
        ESP_LOGE(TAG, "Failed to create news event group");
        return;
    }
    event_group_ = group;

    BaseType_t ok = xTaskCreate(TaskEntry, "news", 6144, this, 2, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create news task");
        vEventGroupDelete(group);
        event_group_ = nullptr;
        return;
    }
    started_ = true;
    ESP_LOGI(TAG, "News service started (%s)", kNewsUrl);
}

void NewsService::TaskEntry(void* arg) {
    auto* self = static_cast<NewsService*>(arg);
    self->Run();
    vTaskDelete(nullptr);
}

void NewsService::OnNetworkConnected() {
    if (event_group_ == nullptr) {
        return;
    }
    online_.store(true);
    xEventGroupSetBits(static_cast<EventGroupHandle_t>(event_group_), kConnectedBit);
}

void NewsService::OnNetworkDisconnected() {
    if (event_group_ == nullptr) {
        return;
    }
    online_.store(false);
    ESP_LOGI(TAG, "Network disconnected, news unavailable until reconnect");
    xEventGroupSetBits(static_cast<EventGroupHandle_t>(event_group_), kDisconnectedBit);
}

void NewsService::Run() {
    auto group = static_cast<EventGroupHandle_t>(event_group_);
    TickType_t wait_ticks = portMAX_DELAY;
    uint32_t retry_delay_ms = kInitialRetryMs;
    bool time_wait_logged = false;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            group, kConnectedBit | kDisconnectedBit | kRefreshBit, pdTRUE, pdFALSE, wait_ticks);

        bool fetch_now = false;
        if (bits & kDisconnectedBit) {
            online_.store(false);
        }
        if (bits & kConnectedBit) {
            online_.store(true);
            retry_delay_ms = kInitialRetryMs;
            fetch_now = true;
        }
        if (bits & kRefreshBit) {
            if (online_.load()) {
                fetch_now = true;
            }
        }
        if (bits == 0) {
            // Timed wait expired: periodic refresh while online.
            fetch_now = online_.load();
        }

        if (fetch_now && online_.load()) {
            time_t now = time(nullptr);
            if (static_cast<int64_t>(now) < kMinValidEpoch) {
                // HTTPS certificate validation needs the server time synced by
                // the OTA/config request; wait for it instead of failing.
                if (!time_wait_logged) {
                    ESP_LOGI(TAG, "Waiting for system time sync before news request");
                    time_wait_logged = true;
                }
                wait_ticks = pdMS_TO_TICKS(kTimeWaitMs);
                continue;
            }
            time_wait_logged = false;

            std::vector<std::string> headlines;
            bool has_new = false;
            if (Fetch(headlines, has_new)) {
                PublishSuccess(headlines, has_new, static_cast<int64_t>(now));
                retry_delay_ms = kInitialRetryMs;
                wait_ticks = pdMS_TO_TICKS(kRefreshIntervalMs);
            } else {
                PublishFailure();
                wait_ticks = pdMS_TO_TICKS(retry_delay_ms);
                ESP_LOGW(TAG, "News request failed, retrying in %u s",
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

bool NewsService::Fetch(std::vector<std::string>& headlines, bool& has_new) {
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGW(TAG, "News request skipped: no network");
        return false;
    }

    auto http = network->CreateHttp(kHttpConnectId);
    if (!http) {
        ESP_LOGW(TAG, "News request skipped: HTTP client unavailable");
        return false;
    }
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Accept", "application/json");

    ESP_LOGI(TAG, "News request: GET %s", kNewsUrl);
    if (auto opened = http->Open("GET", kNewsUrl); !opened) {
        ESP_LOGW(TAG, "News open failed: %s", opened.error().ToString().c_str());
        return false;
    }

    auto status = http->GetStatusCode();
    if (!status) {
        ESP_LOGW(TAG, "News status failed: %s", status.error().ToString().c_str());
        http->Close();
        return false;
    }
    if (*status != 200) {
        ESP_LOGW(TAG, "News request returned HTTP %d", *status);
        http->Close();
        return false;
    }

    std::string body = http->ReadAll();
    http->Close();
    if (body.empty() || body.size() > kMaxResponseBytes) {
        ESP_LOGW(TAG, "News response has unexpected size: %u", static_cast<unsigned>(body.size()));
        return false;
    }
    ESP_LOGI(TAG, "News response: HTTP 200, %u bytes: %.512s", static_cast<unsigned>(body.size()),
             body.c_str());

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "News response is not valid JSON");
        return false;
    }

    bool ok = false;
    std::vector<std::string> parsed;
    bool parsed_has_new = false;
    do {
        cJSON* items = cJSON_GetObjectItem(root, "headlines");
        cJSON* has_new_item = cJSON_GetObjectItem(root, "has_new");
        if (!cJSON_IsArray(items) || !cJSON_IsBool(has_new_item)) {
            ESP_LOGW(TAG, "News response is missing headlines/has_new");
            break;
        }
        parsed_has_new = cJSON_IsTrue(has_new_item);

        const int count = cJSON_GetArraySize(items);
        for (int i = 0; i < count && parsed.size() < kMaxHeadlines; ++i) {
            cJSON* item = cJSON_GetArrayItem(items, i);
            if (!cJSON_IsString(item) || item->valuestring == nullptr ||
                item->valuestring[0] == '\0') {
                continue;
            }
            parsed.emplace_back(item->valuestring);
        }
        ok = true;
    } while (false);

    cJSON_Delete(root);
    if (!ok) {
        return false;
    }

    headlines = std::move(parsed);
    has_new = parsed_has_new;
    return true;
}

void NewsService::PublishSuccess(const std::vector<std::string>& headlines, bool has_new,
                                 int64_t now) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.has_result = true;
        snapshot_.last_failed = false;
        snapshot_.has_new = has_new;
        snapshot_.headlines = headlines;
        snapshot_.updated_at = now;
    }
    ESP_LOGI(TAG, "News updated: has_new=%s, headlines=%u%s", has_new ? "true" : "false",
             static_cast<unsigned>(headlines.size()), headlines.empty() ? "" : ":");
    for (size_t i = 0; i < headlines.size(); ++i) {
        ESP_LOGI(TAG, "  [%u] %s", static_cast<unsigned>(i + 1), headlines[i].c_str());
    }
}

void NewsService::PublishFailure() {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.last_failed = true;
}

std::string NewsService::GetHeadlinesText() {
    Snapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = snapshot_;
    }
    if (event_group_ != nullptr && online_.load()) {
        xEventGroupSetBits(static_cast<EventGroupHandle_t>(event_group_), kRefreshBit);
    }

    if (!online_.load() || snapshot.last_failed || !snapshot.has_result) {
        ESP_LOGW(TAG, "GetHeadlines: news unavailable (online=%d failed=%d has_result=%d)",
                 online_.load() ? 1 : 0, snapshot.last_failed ? 1 : 0, snapshot.has_result ? 1 : 0);
        return "Не удалось получить новости";
    }

    if (!snapshot.has_new) {
        ESP_LOGI(TAG, "GetHeadlines: %u cached headlines, has_new=false",
                 static_cast<unsigned>(snapshot.headlines.size()));
        return "Новых новостей нет";
    }

    std::string text;
    for (size_t i = 0; i < snapshot.headlines.size(); ++i) {
        if (i > 0) {
            text += '\n';
        }
        text += snapshot.headlines[i];
    }
    if (text.empty()) {
        ESP_LOGI(TAG, "GetHeadlines: has_new=true but no headlines");
        return "Новых новостей нет";
    }
    ESP_LOGI(TAG, "GetHeadlines: %u cached headlines, has_new=true",
             static_cast<unsigned>(snapshot.headlines.size()));
    return text;
}
