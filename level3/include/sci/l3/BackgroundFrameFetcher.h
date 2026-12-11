#pragma once

#include <string>
#include <vector>
#include <set>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <memory>
#include <queue>
#include <map>
#include <deque>
#include <list>
#include <optional>
#include <nlohmann/json.hpp>
#include "sci/core/ThreadPool.h"
#include "sci/l3/BufferPool.h"
#include <aws/s3/S3Client.h>
#include <aws/sqs/SQSClient.h>
#include <condition_variable>
#include <chrono>

using json = nlohmann::json;

namespace sci::l3 {

class FrameStorageManager;

struct DiscoveryItem {
    std::string station;
    std::string product;
    std::string key;
    std::chrono::system_clock::time_point last_modified;
};

struct FrameFetcherConfig {
    std::set<std::string> monitored_stations = {"KTLX", "KCRP", "KEWX"};
    std::vector<std::string> products = {};

    int scan_interval_seconds = 10;
    int max_frames_per_station = 100;
    
    int thread_pool_size = 16;
    int max_concurrent_discoveries = 32;
    int discovery_catchup_limit = 200;
    int discovery_queue_threshold = 500;
    int data_lookback_hours = 2;
    uint8_t storage_bits = 8;

    // Cadence-adaptive polling: each station/product is polled at a rate
    // derived from its observed inter-arrival time (see DiscoverySchedule).
    int max_poll_interval_seconds = 90;   // cap when a product is quiet/dead
    int active_window_seconds = 1800;     // no new data this long -> treated as quiet
    
    bool catchup = false;

    // Push-based discovery via SQS. When enabled, the fetcher consumes S3
    // ObjectCreated notifications from a queue instead of polling ListObjectsV2.
    bool use_sqs = false;
    std::string sqs_queue_url;            // e.g. https://sqs.us-east-1.amazonaws.com/123456789012/nexrad-level3
    std::string aws_region = "us-east-1"; // SQS queue region (credentials come from the standard AWS chain)
    int sqs_wait_time_seconds = 20;       // SQS long-poll wait per ReceiveMessage call
    int sqs_max_messages = 10;            // max messages per ReceiveMessage call

    // Data directory of the MRMS daemon, read (never written) for the
    // full-domain precipitation-type grid used by single-site precip type.
    // Empty means "same directory as this daemon's storage" (old layout).
    std::string mrms_data_dir;

};

class BackgroundFrameFetcher {
public:
    struct ObjectRecord {
        std::string key;
        std::chrono::system_clock::time_point last_modified;
    };

    explicit BackgroundFrameFetcher(
        std::shared_ptr<FrameStorageManager> storage,
        const FrameFetcherConfig& config
    );

    ~BackgroundFrameFetcher();

    void start();
    void stop();
    bool is_running() const { return is_running_; }

    void set_monitored_stations(const std::set<std::string>& stations);
    std::set<std::string> get_monitored_stations() const;

    json get_statistics() const;
    
    FrameFetcherConfig get_config() const;
    void set_config(const FrameFetcherConfig& config);
    
    void save_config() const;
    void load_config();

private:
    std::shared_ptr<FrameStorageManager> storage_;
    FrameFetcherConfig config_;
    std::shared_ptr<sci::core::ThreadPool> thread_pool_;
    std::shared_ptr<sci::core::ThreadPool> discovery_pool_;
    std::shared_ptr<BufferPool> buffer_pool_;
    std::shared_ptr<Aws::S3::S3Client> s3_client_;
    // Dedicated client for discovery listings so polling can never starve
    // fetch connections (separate connection pool from s3_client_).
    std::shared_ptr<Aws::S3::S3Client> discovery_s3_client_;
    // Push-mode client. Uses the default AWS credentials chain (env vars,
    // ~/.aws/credentials, IAM role) unlike the anonymous S3 clients above.
    std::unique_ptr<Aws::SQS::SQSClient> sqs_client_;
    std::string base_path_;
    std::atomic<bool> sqs_mode_{false};

    std::thread discovery_thread_;
    std::atomic<bool> is_running_{false};
    std::atomic<bool> should_stop_{false};

    mutable std::mutex config_mutex_;

    // Per (station_product) polling schedule for cadence-adaptive discovery.
    struct DiscoverySchedule {
        std::chrono::system_clock::time_point first_poll{}; // when we started watching
        std::chrono::system_clock::time_point next_poll{};  // deadline for the next listing
        std::chrono::system_clock::time_point last_new{};   // newest object timestamp seen
        std::chrono::seconds interval{10};                  // current poll interval
        std::deque<std::chrono::seconds> gaps;              // recent inter-arrival samples
        bool ever_seen = false;
    };
    std::map<std::string, DiscoverySchedule> discovery_schedules_;
    mutable std::mutex schedules_mutex_;
    
    // Cache of objects discovered (exactly like scwx)
    // station_product -> Map of TimePoint -> ObjectRecord
    std::map<std::string, std::map<std::chrono::system_clock::time_point, ObjectRecord>> objects_;
    std::map<std::string, std::set<std::chrono::system_clock::time_point>> object_dates_;
    std::map<std::string, std::chrono::system_clock::time_point> refresh_date_;
    // station_product -> date prefix -> last key seen for that day (drives S3 StartAfter)
    std::map<std::string, std::map<std::string, std::string>> last_key_by_prefix_;
    mutable std::mutex objects_mutex_;

    // Stats
    std::atomic<uint64_t> frames_fetched_{0};
    std::atomic<uint64_t> frames_failed_{0};
    std::atomic<uint64_t> discovery_listings_{0};
    std::atomic<uint64_t> sqs_polls_{0};
    std::atomic<uint64_t> sqs_messages_received_{0};
    std::atomic<uint64_t> sqs_messages_deleted_{0};
    int cleanup_counter_{0};
    static constexpr int CLEANUP_INTERVAL = 10;
    std::map<std::string, std::string> last_processed_key_; // station_product -> newest key (stats only)
    // station_product -> keys already handled. A set, not a high-water mark:
    // catch-up and SQS deliver keys out of order across worker threads, and a
    // high-water mark silently dropped every older frame that finished late.
    std::map<std::string, std::set<std::string>> processed_keys_;
    static constexpr size_t kProcessedKeysPerProduct = 512;
    bool already_processed(const std::string& station_product, const std::string& key) const;
    void mark_processed(const std::string& station_product, const std::string& key);
    std::map<std::string, uint64_t> station_frame_counts_; // station -> frame count
    std::map<std::string, uint64_t> station_failed_counts_; // station -> failure count
    std::map<std::string, std::chrono::system_clock::time_point> station_last_fetch_time_; // station -> last fetch time
    mutable std::mutex stats_mutex_;

    void discovery_loop();
    std::pair<size_t, size_t> refresh();
    std::tuple<bool, size_t, size_t, std::chrono::system_clock::time_point>
        list_objects(const std::string& station, const std::string& product, std::chrono::system_clock::time_point date);

    // SQS push-mode discovery
    void sqs_poll_loop();
    void poll_sqs_once();
    void delete_sqs_message(const std::string& receipt_handle);
    std::vector<DiscoveryItem> parse_s3_event_notification(const std::string& body);
    std::optional<DiscoveryItem> make_discovery_item_from_key(const std::string& key);

    void update_schedule(const std::string& station_product,
                         std::chrono::system_clock::time_point newest_object_ts,
                         std::chrono::system_clock::time_point poll_time);
    
    bool fetch_and_process(const DiscoveryItem& item);
    std::string ExtractTimestampFromKey(const std::string& key);
    
    std::string get_prefix(const std::string& station, const std::string& product, std::chrono::system_clock::time_point date);
    std::string get_date_key(std::chrono::system_clock::time_point date) const;
    std::chrono::system_clock::time_point get_time_point_from_key(const std::string& key);

    void log_info(const std::string& msg) const;
    void log_error(const std::string& msg) const;
};

} // namespace sci::l3
