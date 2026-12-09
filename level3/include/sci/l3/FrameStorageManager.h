#pragma once

#include <string>
#include <vector>
#include <map>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <chrono>
#include <shared_mutex>
#include <queue>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <sqlite3.h>
#include "sci/l3/LevelIII_Types.h"

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace sci::l3 {

struct AsyncWriteTask {
    enum Type {
        BITMASK,
        VOLUMETRIC_BITMASK,
        FEATURE
    } type;
    
    std::string station;
    int16_t product_code;
    std::string product_name;
    std::string timestamp;
    float elevation;
    uint8_t storage_bits = 8;
    // True when values already span 0..65535 (e.g. DPR). Otherwise 8-bit
    // levels are widened by *257 when storage_bits is 16.
    bool native16 = false;
    float qmin = 0.0f;
    float qmax = 0.0f;
    std::vector<uint8_t> bitmask;
    std::vector<uint16_t> values;
    std::vector<float> elevations;
    uint16_t num_rays;
    uint16_t num_gates;
    float gate_spacing;
    float first_gate;
    FeatureFrame feature;
};

class FrameStorageManager {
public:
    struct FrameMetadata {
        std::string station;
        int16_t product_code;
        std::string product_name;
        std::string timestamp;
        float elevation;
        size_t file_size;
        std::chrono::system_clock::time_point stored_time;
        std::string file_path;
    };

    struct CompressedFrameData {
        json metadata;
        std::vector<uint8_t> binary_data;
    };

    explicit FrameStorageManager(const std::string& base_path = "./data/leveliii", size_t writer_count = 2);
    
    ~FrameStorageManager();
    
    void enqueue_async_write(AsyncWriteTask&& task);
    
    void shutdown_async_storage();

    // Non-blocking: queues a cleanup run on the storage manager's own thread.
    void request_cleanup(int max_frames_per_station);

    bool save_frame_bitmask(
        const std::string& station,
        int16_t product_code,
        const std::string& product_name,
        const std::string& timestamp,
        float elevation,
        uint16_t num_rays,
        uint16_t num_gates,
        float gate_spacing,
        float first_gate,
        const std::vector<uint8_t>& bitmask,
        const std::vector<uint16_t>& values,
        uint8_t storage_bits = 8,
        bool auto_update_index = true,
        float qmin = 0.0f,
        float qmax = 0.0f,
        sqlite3* db = nullptr,
        bool native16 = false
    );
    
    bool save_feature_frame(const FeatureFrame& frame, sqlite3* db = nullptr);

    // Write a station polar precipitation-type overlay into the explicit
    // "precipitation_type" product directory. The category is not derivable
    // from the HHC product code, which maps to hydrometeor_classification for
    // native Level III data.
    bool save_precipitation_type_frame(const RadarFrame& frame, sqlite3* db = nullptr);

    bool save_volumetric_bitmask(
        const std::string& station,
        int16_t product_code,
        const std::string& product_name,
        const std::string& timestamp,
        const std::vector<float>& elevations,
        uint16_t num_rays,
        uint16_t num_gates,
        float gate_spacing,
        float first_gate,
        const std::vector<uint8_t>& bitmask,
        const std::vector<uint16_t>& values,
        uint8_t storage_bits = 8,
        bool auto_update_index = true,
        float qmin = 0.0f,
        float qmax = 0.0f,
        sqlite3* db = nullptr
    );

    bool load_frame_bitmask(
        const std::string& station,
        const std::string& product_name,
        const std::string& timestamp,
        float elevation,
        CompressedFrameData& out_data
    ) const;

    json get_index(const std::string& station, const std::string& storage_category) const;
    
    bool has_timestamp_product(
        const std::string& station,
        const std::string& product_name,
        const std::string& timestamp
    ) const;
    
    void cleanup_old_frames(int max_frames_per_station = 30);
    
    std::string get_base_path() const;
    void set_base_path(const std::string& path);
    
    size_t get_total_disk_usage() const;
    int get_frame_count() const;
    size_t num_pending_tasks() const {
        std::lock_guard<std::mutex> lock(write_queue_mutex_);
        return write_queue_.size();
    }
    
private:
    std::string base_path_;
    sqlite3* db_ = nullptr;
    mutable std::mutex base_path_mutex_;
    mutable std::mutex stats_mutex_;
    // Serializes SQLite writes across writer/cleanup threads (WAL allows a
    // single writer at a time; we parallelize compression + file I/O instead).
    mutable std::mutex sqlite_write_mutex_;
    std::atomic<size_t> total_disk_usage_{0};
    std::atomic<int> total_frame_count_{0};
    
    std::queue<AsyncWriteTask> write_queue_;
    mutable std::mutex write_queue_mutex_;
    std::condition_variable write_queue_cv_;
    std::condition_variable write_queue_full_cv_;
    std::vector<std::thread> storage_threads_;
    std::atomic<bool> async_storage_running_{false};
    std::atomic<bool> async_storage_stop_{false};

    // Background cleanup thread + trigger flag
    std::thread cleanup_thread_;
    mutable std::mutex cleanup_mutex_;
    std::condition_variable cleanup_cv_;
    int cleanup_requested_ = 0;
    
    const size_t MAX_WRITE_QUEUE_SIZE = 500;
    
    void async_storage_loop();
    void cleanup_loop();
    void process_write_task(const AsyncWriteTask& task, sqlite3* db);

    // Cached prepared INSERT statement per SQLite connection. Guarded by
    // sqlite_write_mutex_; avoids re-preparing on every frame save.
    std::map<sqlite3*, sqlite3_stmt*> cached_insert_stmts_;
    sqlite3_stmt* get_insert_stmt(sqlite3* db);
    void release_insert_stmt(sqlite3* db);
    
    bool ensure_directory_exists(const std::string& path) const;
    std::string get_frame_path(
        const std::string& station,
        int16_t product_code,
        const std::string& product_name,
        const std::string& timestamp,
        float elevation
    ) const;
    
    std::vector<FrameMetadata> scan_directory(
        const std::string& station,
        const std::string& storage_category
    ) const;
};

} // namespace sci::l3
