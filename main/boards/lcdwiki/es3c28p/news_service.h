#ifndef ES3C28P_NEWS_SERVICE_H
#define ES3C28P_NEWS_SERVICE_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

// Background news client for the ES3C28P board. The worker task performs
// HTTPS requests to st-pb.ru/ainews.php so the application event loop never
// waits on the network:
//   - service polls use `?test=1` and never consume unread news for the user;
//   - each News.GetHeadlines tool call queues a real request (without `test`),
//     whose result is delivered asynchronously to the tool completion.
class NewsService {
public:
    using Completion = std::function<void(std::string)>;

    NewsService();
    ~NewsService();
    NewsService(const NewsService&) = delete;
    NewsService& operator=(const NewsService&) = delete;

    // Starts the worker task. Call before StartNetwork() so the initial network
    // Connected event triggers the first service poll.
    void Start();

    void OnNetworkConnected();
    void OnNetworkDisconnected();

    // Queues a real user-requested fetch (no `test` parameter). The completion
    // is called exactly once with the LLM text, possibly from the worker task.
    void RequestHeadlines(Completion completion);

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

    void Run();
    static void TaskEntry(void* arg);
    bool Fetch(const char* url, const char* kind, std::vector<std::string>& headlines,
               bool& has_new);
    static std::string FormatHeadlines(const std::vector<std::string>& headlines, bool has_new);
    std::vector<Completion> TakePendingRequests();
    void FailPendingRequests();

    std::mutex mutex_;
    std::vector<Completion> pending_requests_;
    void* event_group_ = nullptr;
    std::atomic<bool> online_{false};
    bool started_ = false;
};

#endif  // ES3C28P_NEWS_SERVICE_H
