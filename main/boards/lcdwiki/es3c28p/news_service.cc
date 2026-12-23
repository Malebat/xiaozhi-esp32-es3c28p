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
constexpr uint32_t kUserRequestBit = BIT2;
// Real request made on behalf of the user (no `test`): the service marks the
// returned headlines as sent so they are not repeated on the next request.
constexpr const char* kNewsUserUrl = "https://st-pb.ru/ainews.php";
// Service/background poll: `test` does not consume unread news for the user.
constexpr const char* kNewsTestUrl = "https://st-pb.ru/ainews.php?test=1";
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
    ESP_LOGI(TAG, "News service started (user %s, service poll %s)", kNewsUserUrl, kNewsTestUrl);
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

void NewsService::RequestHeadlines(Completion completion) {
    if (!started_ || event_group_ == nullptr || !completion) {
        if (completion) {
            completion("Не удалось получить новости");
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_requests_.push_back(std::move(completion));
    }
    xEventGroupSetBits(static_cast<EventGroupHandle_t>(event_group_), kUserRequestBit);
}

std::vector<NewsService::Completion> NewsService::TakePendingRequests() {
    std::vector<Completion> pending;
    std::lock_guard<std::mutex> lock(mutex_);
    pending.swap(pending_requests_);
    return pending;
}

void NewsService::FailPendingRequests() {
    auto pending = TakePendingRequests();
    for (auto& completion : pending) {
        completion("Не удалось получить новости");
    }
    if (!pending.empty()) {
        ESP_LOGW(TAG, "News user request failed: offline");
    }
}

void NewsService::Run() {
    auto group = static_cast<EventGroupHandle_t>(event_group_);
    TickType_t wait_ticks = portMAX_DELAY;
    uint32_t retry_delay_ms = kInitialRetryMs;
    bool time_wait_logged = false;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            group, kConnectedBit | kDisconnectedBit | kUserRequestBit, pdTRUE, pdFALSE, wait_ticks);

        bool poll_now = false;
        if (bits & kDisconnectedBit) {
            online_.store(false);
            FailPendingRequests();
        }
        if (bits & kConnectedBit) {
            online_.store(true);
            retry_delay_ms = kInitialRetryMs;
            poll_now = true;
        }
        if (bits == 0) {
            // Timed wait expired: periodic service poll while online.
            poll_now = online_.load();
        }

        // User-requested headlines (real GET, no `test`) take priority over the
        // background test poll.
        size_t pending_count = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_count = pending_requests_.size();
        }
        if (pending_count > 0) {
            if (!online_.load()) {
                FailPendingRequests();
                wait_ticks = portMAX_DELAY;
                continue;
            }
            time_t now = time(nullptr);
            if (static_cast<int64_t>(now) < kMinValidEpoch) {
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
            bool ok = Fetch(kNewsUserUrl, "user", headlines, has_new);
            std::string text =
                ok ? FormatHeadlines(headlines, has_new) : "Не удалось получить новости";
            if (ok) {
                ESP_LOGI(TAG, "News user request updated: has_new=%s, headlines=%u:",
                         has_new ? "true" : "false", static_cast<unsigned>(headlines.size()));
                for (size_t i = 0; i < headlines.size(); ++i) {
                    ESP_LOGI(TAG, "  [%u] %s", static_cast<unsigned>(i + 1), headlines[i].c_str());
                }
            } else {
                ESP_LOGW(TAG, "News user request failed");
            }
            auto pending = TakePendingRequests();
            for (auto& completion : pending) {
                completion(text);
            }
            retry_delay_ms = kInitialRetryMs;
            wait_ticks = pdMS_TO_TICKS(kRefreshIntervalMs);
            continue;
        }

        if (poll_now && online_.load()) {
            time_t now = time(nullptr);
            if (static_cast<int64_t>(now) < kMinValidEpoch) {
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
            if (Fetch(kNewsTestUrl, "test", headlines, has_new)) {
                ESP_LOGI(TAG, "Service news poll updated: has_new=%s, headlines=%u",
                         has_new ? "true" : "false", static_cast<unsigned>(headlines.size()));
                retry_delay_ms = kInitialRetryMs;
                wait_ticks = pdMS_TO_TICKS(kRefreshIntervalMs);
            } else {
                wait_ticks = pdMS_TO_TICKS(retry_delay_ms);
                ESP_LOGW(TAG, "Service news poll failed, retrying in %u s",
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

bool NewsService::Fetch(const char* url, const char* kind, std::vector<std::string>& headlines,
                        bool& has_new) {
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

    ESP_LOGI(TAG, "News request (%s): GET %s", kind, url);
    if (auto opened = http->Open("GET", url); !opened) {
        ESP_LOGW(TAG, "News open failed (%s): %s", kind, opened.error().ToString().c_str());
        return false;
    }

    auto status = http->GetStatusCode();
    if (!status) {
        ESP_LOGW(TAG, "News status failed (%s): %s", kind, status.error().ToString().c_str());
        http->Close();
        return false;
    }
    if (*status != 200) {
        ESP_LOGW(TAG, "News request returned HTTP %d (%s)", *status, kind);
        http->Close();
        return false;
    }

    std::string body = http->ReadAll();
    http->Close();
    if (body.empty() || body.size() > kMaxResponseBytes) {
        ESP_LOGW(TAG, "News response has unexpected size (%s): %u", kind,
                 static_cast<unsigned>(body.size()));
        return false;
    }
    ESP_LOGI(TAG, "News response (%s): HTTP 200, %u bytes: %.512s", kind,
             static_cast<unsigned>(body.size()), body.c_str());

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "News response is not valid JSON (%s)", kind);
        return false;
    }

    bool ok = false;
    std::vector<std::string> parsed;
    bool parsed_has_new = false;
    do {
        cJSON* items = cJSON_GetObjectItem(root, "headlines");
        cJSON* has_new_item = cJSON_GetObjectItem(root, "has_new");
        if (!cJSON_IsArray(items) || !cJSON_IsBool(has_new_item)) {
            ESP_LOGW(TAG, "News response is missing headlines/has_new (%s)", kind);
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

std::string NewsService::FormatHeadlines(const std::vector<std::string>& headlines, bool has_new) {
    if (!has_new) {
        return "Новых новостей нет";
    }
    std::string text;
    for (size_t i = 0; i < headlines.size(); ++i) {
        if (i > 0) {
            text += '\n';
        }
        text += headlines[i];
    }
    if (text.empty()) {
        return "Новых новостей нет";
    }
    return text;
}
