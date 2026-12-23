#ifndef ES3C28P_NEWS_SERVICE_H
#define ES3C28P_NEWS_SERVICE_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Background news client for the ES3C28P board. The worker task performs the
// HTTPS request to st-pb.ru/ainews.php, so the application event loop and MCP
// tool callbacks only read the cached result and never wait on the network.
class NewsService {
public:
    NewsService();
    ~NewsService();
    NewsService(const NewsService&) = delete;
    NewsService& operator=(const NewsService&) = delete;

    // Starts the worker task. Call before StartNetwork() so the initial network
    // Connected event triggers the first request.
    void Start();

    void OnNetworkConnected();
    void OnNetworkDisconnected();

    // Returns the text for the LLM from the latest successful fetch and wakes
    // the worker to refresh in the background.
    std::string GetHeadlinesText();

private:
    static constexpr int kHttpConnectId = 5;
    static constexpr int kHttpTimeoutMs = 8000;
    static constexpr uint32_t kRefreshIntervalMs = 5 * 60 * 1000;
    static constexpr uint32_t kInitialRetryMs = 30 * 1000;
    static constexpr uint32_t kMaxRetryMs = 5 * 60 * 1000;
    static constexpr uint32_t kTimeWaitMs = 5000;
    static constexpr int64_t kMinValidEpoch = 1700000000;  // late 2023
    static constexpr size_t kMaxResponseBytes = 16 * 1024;
    static constexpr size_t kMaxHeadlines = 5;

    struct Snapshot {
        bool has_result = false;
        bool last_failed = false;
        bool has_new = false;
        std::vector<std::string> headlines;
        int64_t updated_at = 0;
    };

    void Run();
    static void TaskEntry(void* arg);
    bool Fetch(std::vector<std::string>& headlines, bool& has_new);
    void PublishSuccess(const std::vector<std::string>& headlines, bool has_new, int64_t now);
    void PublishFailure();

    std::mutex mutex_;
    Snapshot snapshot_;
    void* event_group_ = nullptr;
    std::atomic<bool> online_{false};
    bool started_ = false;
};

#endif  // ES3C28P_NEWS_SERVICE_H
