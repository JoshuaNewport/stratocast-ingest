#include "leveliii/FrameStorageManager.h"
#include "leveliii/ZlibUtils.h"
#include "leveliii/ProductDatabase.h"
#include "RdaWriter.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace leveliii {

namespace {
    bool VERBOSE_LOGGING = false;

    bool IsVilProductCode(int16_t product_code) {
        return product_code == 57 || product_code == 134;
    }

    void log_info(const std::string& msg) {
        if (VERBOSE_LOGGING) std::cout << "ℹ️  " << msg << std::endl;
    }

    void set_verbose_logging(bool verbose) {
        VERBOSE_LOGGING = verbose;
    }

    void log_error(const std::string& msg) {
        std::cerr << "❌ " << msg << std::endl;
    }
}

FrameStorageManager::FrameStorageManager(const std::string& base_path, size_t writer_count)
    : base_path_(base_path) {
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        ensure_directory_exists(base_path_);
    }

    // Initialize SQLite database
    std::string db_path = base_path_ + "/index.db";
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        log_error("Failed to open database: " + std::string(sqlite3_errmsg(db_)));
    } else {
        // Enable WAL mode for better concurrency; NORMAL avoids the fsync
        // cost per commit while remaining crash-safe against corruption.
        sqlite3_exec(db_, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
        sqlite3_exec(db_, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
        
        // Create frames table
        const char* create_table_sql = 
            "CREATE TABLE IF NOT EXISTS frames ("
            "station TEXT, "
            "product_code INTEGER, "
            "product_name TEXT, "
            "timestamp TEXT, "
            "filename TEXT, "
            "PRIMARY KEY (station, product_name, timestamp, filename)"
            ");";
        
        char* err_msg = nullptr;
        if (sqlite3_exec(db_, create_table_sql, nullptr, nullptr, &err_msg) != SQLITE_OK) {
            log_error("SQL error: " + std::string(err_msg));
            sqlite3_free(err_msg);
        }
        
        // Create indexes for faster querying
        sqlite3_exec(db_, "CREATE INDEX IF NOT EXISTS idx_station_product ON frames(station, product_name);", nullptr, nullptr, nullptr);
        sqlite3_exec(db_, "CREATE INDEX IF NOT EXISTS idx_timestamp ON frames(timestamp);", nullptr, nullptr, nullptr);
    }

    size_t usage = 0;
    int count = 0;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        if (fs::exists(base_path_)) {
            for (const auto& entry : fs::recursive_directory_iterator(base_path_)) {
                if (entry.is_regular_file()) {
                    usage += entry.file_size();
                    if (entry.path().extension() == ".RDA") {
                        count++;
                    }
                }
            }
        }
    }
    total_disk_usage_.store(usage);
    total_frame_count_.store(count);

    async_storage_running_.store(true);
    async_storage_stop_.store(false);
    writer_count = std::max<size_t>(1, writer_count);
    for (size_t i = 0; i < writer_count; ++i) {
        storage_threads_.emplace_back([this]() { this->async_storage_loop(); });
    }
    cleanup_thread_ = std::thread([this]() { this->cleanup_loop(); });
    log_info("FrameStorageManager initialized with " + std::to_string(writer_count) +
             " async storage threads, base_path=" + base_path_);
}

FrameStorageManager::~FrameStorageManager() {
    shutdown_async_storage();
    if (db_) {
        std::lock_guard<std::mutex> lock(sqlite_write_mutex_);
        release_insert_stmt(db_);
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

void FrameStorageManager::enqueue_async_write(AsyncWriteTask&& task) {
    log_info("Enqueuing async write: " + task.product_name + " station=" + task.station);
    {
        std::unique_lock<std::mutex> lock(write_queue_mutex_);
        write_queue_full_cv_.wait(lock, [this]() {
            return write_queue_.size() < MAX_WRITE_QUEUE_SIZE || async_storage_stop_.load();
        });

        if (async_storage_stop_.load()) {
            log_error("Storage stopped, cannot enqueue task");
            return;
        }

        write_queue_.push(std::move(task));
        log_info("Task enqueued, queue size now: " + std::to_string(write_queue_.size()));
    }
    write_queue_cv_.notify_one();
}

void FrameStorageManager::shutdown_async_storage() {
    if (!async_storage_running_.load()) return;

    {
        std::lock_guard<std::mutex> lock(write_queue_mutex_);
        async_storage_stop_.store(true);
    }
    write_queue_cv_.notify_all();
    write_queue_full_cv_.notify_all();

    {
        std::lock_guard<std::mutex> lock(cleanup_mutex_);
        async_storage_stop_.store(true);
    }
    cleanup_cv_.notify_all();

    for (auto& thread : storage_threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    if (cleanup_thread_.joinable()) {
        cleanup_thread_.join();
    }

    async_storage_running_.store(false);
}

void FrameStorageManager::request_cleanup(int max_frames_per_station) {
    {
        std::lock_guard<std::mutex> lock(cleanup_mutex_);
        cleanup_requested_ = std::max(cleanup_requested_, max_frames_per_station);
    }
    cleanup_cv_.notify_one();
}

void FrameStorageManager::async_storage_loop() {
    // Each writer thread gets its own SQLite connection; writes are serialized
    // on sqlite_write_mutex_ (WAL permits one writer), so the parallel benefit
    // comes from compression + file I/O, not concurrent DB inserts.
    sqlite3* write_db = nullptr;
    bool db_opened = false;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        std::string db_path = base_path_ + "/index.db";
        db_opened = (sqlite3_open(db_path.c_str(), &write_db) == SQLITE_OK);
    }
    if (db_opened) {
        sqlite3_exec(write_db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
        sqlite3_exec(write_db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
    } else {
        log_error("Failed to open writer database connection");
    }

    while (true) {
        AsyncWriteTask task;
        {
            std::unique_lock<std::mutex> lock(write_queue_mutex_);
            write_queue_cv_.wait(lock, [this]() {
                return async_storage_stop_.load() || !write_queue_.empty();
            });

            if (async_storage_stop_.load() && write_queue_.empty()) {
                break;
            }

            if (!write_queue_.empty()) {
                task = std::move(write_queue_.front());
                write_queue_.pop();
                write_queue_full_cv_.notify_one();
            } else {
                continue;
            }
        }

        if (VERBOSE_LOGGING) {
            std::cout << "ℹ️  Processing async write task: product=" << task.product_name
                      << " station=" << task.station << " timestamp=" << task.timestamp
                      << " elevation=" << task.elevation << std::endl;
        }
        process_write_task(task, db_opened ? write_db : nullptr);
    }

    if (write_db) {
        {
            std::lock_guard<std::mutex> lock(sqlite_write_mutex_);
            release_insert_stmt(write_db);
        }
        sqlite3_close(write_db);
    }
}

sqlite3_stmt* FrameStorageManager::get_insert_stmt(sqlite3* db) {
    auto it = cached_insert_stmts_.find(db);
    if (it != cached_insert_stmts_.end()) return it->second;

    const char* sql =
        "INSERT OR REPLACE INTO frames (station, product_code, product_name, timestamp, filename) "
        "VALUES (?, ?, ?, ?, ?);";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        log_error("Failed to prepare insert statement: " + std::string(sqlite3_errmsg(db)));
        return nullptr;
    }
    cached_insert_stmts_[db] = stmt;
    return stmt;
}

void FrameStorageManager::release_insert_stmt(sqlite3* db) {
    auto it = cached_insert_stmts_.find(db);
    if (it != cached_insert_stmts_.end()) {
        sqlite3_finalize(it->second);
        cached_insert_stmts_.erase(it);
    }
}

void FrameStorageManager::cleanup_loop() {
    std::unique_lock<std::mutex> lock(cleanup_mutex_);
    while (true) {
        cleanup_cv_.wait(lock, [this]() {
            return async_storage_stop_.load() || cleanup_requested_ > 0;
        });

        if (async_storage_stop_.load()) {
            break;
        }

        int max_frames = cleanup_requested_;
        cleanup_requested_ = 0;
        lock.unlock();
        try {
            cleanup_old_frames(max_frames);
        } catch (const std::exception& e) {
            log_error("Cleanup failed: " + std::string(e.what()));
        }
        lock.lock();
    }
}

void FrameStorageManager::process_write_task(const AsyncWriteTask& task, sqlite3* db) {
    try {
        switch (task.type) {
            case AsyncWriteTask::BITMASK:
                save_frame_bitmask(task.station, task.product_code, task.product_name, task.timestamp, task.elevation,
                                  task.num_rays, task.num_gates, task.gate_spacing, task.first_gate,
                                  task.bitmask, task.values, task.storage_bits, true, task.qmin, task.qmax, db,
                                  task.native16);
                break;
            case AsyncWriteTask::VOLUMETRIC_BITMASK:
                save_volumetric_bitmask(task.station, task.product_code, task.product_name, task.timestamp,
                                       task.elevations, task.num_rays, task.num_gates,
                                       task.gate_spacing, task.first_gate,
                                       task.bitmask, task.values, task.storage_bits, true, task.qmin, task.qmax, db);
                break;
            case AsyncWriteTask::FEATURE:
                save_feature_frame(task.feature, db);
                break;
        }
    } catch (const std::exception& e) {
        log_error("Error processing async write task: " + std::string(e.what()));
    }
}

bool FrameStorageManager::ensure_directory_exists(const std::string& path) const {
    try {
        if (!fs::exists(path)) {
            fs::create_directories(path);
        }
        return fs::is_directory(path);
    } catch (const std::exception& e) {
        log_error("Failed to create directory " + path + ": " + e.what());
        return false;
    }
}

std::string FrameStorageManager::get_frame_path(const std::string& station, int16_t product_code, const std::string& product_name, const std::string& timestamp, float elevation) const {
    const char* storage_category = GetProductStorageCategory(product_code);
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        oss << base_path_ << "/" << station << "/" << storage_category << "/" << timestamp << "/" << std::fixed << std::setprecision(1) << elevation << ".RDA";
    }
    return oss.str();
}

bool FrameStorageManager::save_frame_bitmask(const std::string& station, int16_t product_code, const std::string& product_name, const std::string& timestamp, float elevation, uint16_t num_rays, uint16_t num_gates, float gate_spacing, float first_gate, const std::vector<uint8_t>& bitmask, const std::vector<uint16_t>& values, uint8_t storage_bits, bool auto_update_index, float qmin, float qmax, sqlite3* db, bool native16) {
    // VIL/DVL are composite products with no native tilt. Normalize here as a
    // defensive backstop so all writers produce 0.0.RDA with e=0.0.
    if (IsVilProductCode(product_code)) {
        elevation = 0.0f;
    }

    log_info("save_frame_bitmask: " + station + "/" + product_name + "/" + timestamp + " elev=" + std::to_string(elevation) + " rays=" + std::to_string(num_rays) + " gates=" + std::to_string(num_gates) + " values=" + std::to_string(values.size()));

    const char* storage_category = GetProductStorageCategory(product_code);
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        dir = base_path_ + "/" + station + "/" + storage_category + "/" + timestamp;
    }
    if (!ensure_directory_exists(dir)) {
        log_error("Failed to create directory: " + dir);
        return false;
    }

    json metadata = {
        {"s", station}, {"pc", product_code}, {"p", product_name}, {"t", timestamp}, {"e", elevation},
        {"f", "b"}, {"b", (int)storage_bits}, {"r", num_rays}, {"g", num_gates}, {"gs", gate_spacing},
        {"fg", first_gate}, {"v", values.size()}, {"qmin", qmin}, {"qmax", qmax}
    };

    std::string metadata_str = metadata.dump();
    uint32_t metadata_size = (uint32_t)metadata_str.size();

    uint32_t values_bytes = values.size() * (storage_bits / 8);
    std::vector<uint8_t> uncompressed;
    uncompressed.reserve(4 + metadata_size + bitmask.size() + values_bytes);
    uncompressed.insert(uncompressed.end(), reinterpret_cast<uint8_t*>(&metadata_size), reinterpret_cast<uint8_t*>(&metadata_size) + 4);
    uncompressed.insert(uncompressed.end(), metadata_str.begin(), metadata_str.end());
    uncompressed.insert(uncompressed.end(), bitmask.begin(), bitmask.end());
    
    if (storage_bits == 16) {
        std::vector<uint16_t> values16;
        values16.reserve(values.size());
        for (auto v : values) {
            uint16_t val = v;
            if (!native16 && val <= 255) val = val * 257;
            values16.push_back(val);
        }
        uncompressed.insert(uncompressed.end(), reinterpret_cast<const uint8_t*>(values16.data()), reinterpret_cast<const uint8_t*>(values16.data()) + values.size() * 2);
    } else {
        std::vector<uint8_t> values8;
        values8.reserve(values.size());
        for (auto v : values) values8.push_back(static_cast<uint8_t>(v));
        uncompressed.insert(uncompressed.end(), values8.begin(), values8.end());
    }

    auto compressed = ZlibUtils::gzip_compress(uncompressed.data(), uncompressed.size());
    if (compressed.empty()) return false;

    std::string file_path = get_frame_path(station, product_code, product_name, timestamp, elevation);
    log_info("Writing to file: " + file_path + " size=" + std::to_string(compressed.size()));

    bool existed = fs::exists(file_path);
    size_t old_size = existed ? fs::file_size(file_path) : 0;

    std::ofstream file(file_path, std::ios::binary);
    if (!file.is_open()) {
        log_error("Failed to open file for writing: " + file_path);
        return false;
    }
    file.write(reinterpret_cast<const char*>(compressed.data()), compressed.size());
    if (!file.good()) {
        log_error("Failed to write to file: " + file_path);
        file.close();
        return false;
    }
    file.close();

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) {
            total_frame_count_++;
        }
        total_disk_usage_ += (compressed.size() - old_size);
    }

    sqlite3* write_db = db ? db : db_;
    if (write_db) {
        // Serialize DB writes; WAL allows one writer, so this avoids the
        // previous busy-wait retry loop entirely.
        std::lock_guard<std::mutex> lock(sqlite_write_mutex_);
        sqlite3_stmt* stmt = get_insert_stmt(write_db);
        if (stmt) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            std::string filename = fs::path(file_path).filename().string();
            sqlite3_bind_text(stmt, 1, station.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, product_code);
            sqlite3_bind_text(stmt, 3, storage_category, -1, SQLITE_TRANSIENT); // Use storage_category as product_name
            sqlite3_bind_text(stmt, 4, timestamp.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, filename.c_str(), -1, SQLITE_TRANSIENT);

            int rc = sqlite3_step(stmt);
            if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                log_error("Failed to insert frame into database: " + std::string(sqlite3_errmsg(write_db)));
            }
        }
    }

    log_info("Successfully saved: " + file_path);
    return true;
}

bool FrameStorageManager::save_precipitation_type_frame(const RadarFrame& frame, sqlite3* db) {
    const std::string storage_category = "precipitation_type";
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        dir = base_path_ + "/" + frame.station_id + "/" + storage_category + "/" + frame.timestamp;
    }
    if (!ensure_directory_exists(dir)) {
        log_error("Failed to create directory: " + dir);
        return false;
    }

    std::ostringstream elev;
    elev << std::fixed << std::setprecision(1) << frame.elevation;
    const std::string filename = elev.str() + ".RDA";
    const fs::path final_path = fs::path(dir) / filename;
    const fs::path temp_path = fs::path(dir) / (filename + ".tmp");

    std::error_code ec;
    const bool existed = fs::exists(final_path, ec);
    const size_t old_size = existed ? fs::file_size(final_path, ec) : 0;
    if (!RdaWriter::Write(temp_path.string(), frame)) {
        log_error("Failed to write precipitation type frame: " + temp_path.string());
        return false;
    }
    fs::rename(temp_path, final_path, ec);
    if (ec) {
        log_error("Failed to publish precipitation type frame " + final_path.string() +
                  ": " + ec.message());
        std::error_code remove_ec;
        fs::remove(temp_path, remove_ec);
        return false;
    }

    const size_t new_size = fs::file_size(final_path, ec);
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) total_frame_count_++;
        total_disk_usage_ += new_size - old_size;
    }

    sqlite3* write_db = db ? db : db_;
    if (write_db) {
        std::lock_guard<std::mutex> lock(sqlite_write_mutex_);
        sqlite3_stmt* stmt = get_insert_stmt(write_db);
        if (stmt) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, frame.station_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, frame.product_code);
            sqlite3_bind_text(stmt, 3, storage_category.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, frame.timestamp.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, filename.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) != SQLITE_DONE) {
                log_error("Failed to index precipitation type frame: " +
                          std::string(sqlite3_errmsg(write_db)));
            }
        }
    }

    log_info("Successfully saved precipitation type: " + final_path.string());
    return true;
}

bool FrameStorageManager::save_feature_frame(const FeatureFrame& frame, sqlite3* db) {
    const char* storage_category = GetProductStorageCategory(frame.product_code);
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        dir = base_path_ + "/" + frame.station_id + "/" + storage_category + "/" + frame.timestamp;
    }
    if (!ensure_directory_exists(dir)) {
        log_error("Failed to create directory: " + dir);
        return false;
    }

    const std::string file_path = get_frame_path(frame.station_id, frame.product_code,
                                                 frame.product_name, frame.timestamp, 0.0f);
    const bool existed = fs::exists(file_path);
    const size_t old_size = existed ? fs::file_size(file_path) : 0;

    log_info("save_feature_frame: " + file_path + " features=" +
             std::to_string(frame.features.size()) + " text_lines=" +
             std::to_string(frame.text_lines.size()));

    if (!RdaWriter::WriteFeature(file_path, frame)) {
        log_error("Failed to write feature frame: " + file_path);
        return false;
    }

    const size_t new_size = fs::exists(file_path) ? fs::file_size(file_path) : 0;
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) {
            total_frame_count_++;
        }
        total_disk_usage_ += (new_size - old_size);
    }

    sqlite3* write_db = db ? db : db_;
    if (write_db) {
        std::lock_guard<std::mutex> lock(sqlite_write_mutex_);
        sqlite3_stmt* stmt = get_insert_stmt(write_db);
        if (stmt) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            const std::string filename = fs::path(file_path).filename().string();
            sqlite3_bind_text(stmt, 1, frame.station_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, frame.product_code);
            sqlite3_bind_text(stmt, 3, storage_category, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, frame.timestamp.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, filename.c_str(), -1, SQLITE_TRANSIENT);

            const int rc = sqlite3_step(stmt);
            if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                log_error("Failed to insert feature frame into database: " +
                          std::string(sqlite3_errmsg(write_db)));
            }
        }
    }

    log_info("Successfully saved feature frame: " + file_path);
    return true;
}

bool FrameStorageManager::save_volumetric_bitmask(const std::string& station, int16_t product_code, const std::string& product_name, const std::string& timestamp, const std::vector<float>& elevations, uint16_t num_rays, uint16_t num_gates, float gate_spacing, float first_gate, const std::vector<uint8_t>& bitmask, const std::vector<uint16_t>& values, uint8_t storage_bits, bool auto_update_index, float qmin, float qmax, sqlite3* db) {
    const char* storage_category = GetProductStorageCategory(product_code);
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        dir = base_path_ + "/" + station + "/" + storage_category + "/" + timestamp;
    }
    if (!ensure_directory_exists(dir)) return false;

    json metadata = {
        {"s", station}, {"p", product_name}, {"t", timestamp},
        {"f", "b"}, {"b", (int)storage_bits}, {"tilts", elevations}, {"r", num_rays}, {"g", num_gates},
        {"gs", gate_spacing}, {"fg", first_gate}, {"v", values.size()}, {"qmin", qmin}, {"qmax", qmax}
    };

    std::string metadata_str = metadata.dump();
    uint32_t metadata_size = (uint32_t)metadata_str.size();

    uint32_t values_bytes = values.size() * (storage_bits / 8);
    std::vector<uint8_t> uncompressed;
    uncompressed.reserve(4 + metadata_size + bitmask.size() + values_bytes);
    uncompressed.insert(uncompressed.end(), reinterpret_cast<uint8_t*>(&metadata_size), reinterpret_cast<uint8_t*>(&metadata_size) + 4);
    uncompressed.insert(uncompressed.end(), metadata_str.begin(), metadata_str.end());
    uncompressed.insert(uncompressed.end(), bitmask.begin(), bitmask.end());
    
    if (storage_bits == 16) {
        std::vector<uint16_t> values16;
        values16.reserve(values.size());
        for (auto v : values) {
            uint16_t val = v;
            if (val <= 255) val = val * 257;
            values16.push_back(val);
        }
        uncompressed.insert(uncompressed.end(), reinterpret_cast<const uint8_t*>(values16.data()), reinterpret_cast<const uint8_t*>(values16.data()) + values.size() * 2);
    } else {
        std::vector<uint8_t> values8;
        values8.reserve(values.size());
        for (auto v : values) values8.push_back(static_cast<uint8_t>(v));
        uncompressed.insert(uncompressed.end(), values8.begin(), values8.end());
    }

    auto compressed = ZlibUtils::gzip_compress(uncompressed.data(), uncompressed.size());
    if (compressed.empty()) return false;

    std::string file_path = dir + "/volumetric.RDA";

    bool existed = fs::exists(file_path);
    size_t old_size = existed ? fs::file_size(file_path) : 0;

    std::ofstream file(file_path, std::ios::binary);
    if (!file.is_open()) return false;
    file.write(reinterpret_cast<const char*>(compressed.data()), compressed.size());
    file.close();

    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (!existed) {
            total_frame_count_++;
        }
        total_disk_usage_ += (compressed.size() - old_size);
    }

    sqlite3* write_db = db ? db : db_;
    if (write_db) {
        std::lock_guard<std::mutex> lock(sqlite_write_mutex_);
        sqlite3_stmt* stmt = get_insert_stmt(write_db);
        if (stmt) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            std::string filename = fs::path(file_path).filename().string();
            sqlite3_bind_text(stmt, 1, station.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, product_code);
            sqlite3_bind_text(stmt, 3, storage_category, -1, SQLITE_TRANSIENT); // Use storage_category as product_name
            sqlite3_bind_text(stmt, 4, timestamp.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 5, filename.c_str(), -1, SQLITE_TRANSIENT);

            int rc = sqlite3_step(stmt);
            if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                log_error("Failed to insert volumetric frame into database: " + std::string(sqlite3_errmsg(write_db)));
            }
        }
    }

    return true;
}

json FrameStorageManager::get_index(const std::string& station, const std::string& storage_category) const {
    if (!db_) return json::object();

    json index = {
        {"s", station}, {"c", storage_category},
        {"u", std::chrono::system_clock::now().time_since_epoch().count()},
        {"f", json::array()}
    };

    const char* sql = "SELECT timestamp, filename FROM frames WHERE station = ? AND product_name = ? ORDER BY timestamp ASC, filename ASC;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, station.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, storage_category.c_str(), -1, SQLITE_TRANSIENT);

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            std::string ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            std::string fname = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            index["f"].push_back({{"t", ts}, {"f", fname}});
        }
        sqlite3_finalize(stmt);
    }
    
    index["count"] = index["f"].size();
    return index;
}

bool FrameStorageManager::has_timestamp_product(const std::string& station, const std::string& product_name, const std::string& timestamp) const {
    if (!db_) return false;

    const char* sql = "SELECT 1 FROM frames WHERE station = ? AND product_name = ? AND timestamp = ? LIMIT 1;";
    sqlite3_stmt* stmt;
    bool exists = false;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, station.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, product_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, timestamp.c_str(), -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) == SQLITE_ROW) {
            exists = true;
        }
        sqlite3_finalize(stmt);
    }
    return exists;
}

std::vector<FrameStorageManager::FrameMetadata> FrameStorageManager::scan_directory(const std::string& station, const std::string& storage_category) const {
    std::vector<FrameMetadata> frames;

    std::string station_path;
    {
        std::lock_guard<std::mutex> lock(base_path_mutex_);
        station_path = base_path_ + "/" + station + "/" + storage_category;
    }
    if (!fs::exists(station_path)) return frames;

    for (const auto& ts_entry : fs::directory_iterator(station_path)) {
        if (!ts_entry.is_directory()) continue;

        std::string timestamp = ts_entry.path().filename().string();

        for (const auto& f_entry : fs::directory_iterator(ts_entry.path())) {
            if (f_entry.is_regular_file() && f_entry.path().extension() == ".RDA" && f_entry.path().filename() != "volumetric.RDA") {
                std::string filename = f_entry.path().stem().string();

                FrameMetadata meta;
                meta.station = station;
                meta.product_name = storage_category;
                meta.timestamp = timestamp;
                try {
                    meta.elevation = std::stof(filename);
                    meta.file_size = f_entry.file_size();
                    meta.file_path = f_entry.path().string();
                    frames.push_back(meta);
                } catch (...) {}
            }
        }
    }

    std::sort(frames.begin(), frames.end(), [](const FrameMetadata& a, const FrameMetadata& b) {
        if (a.timestamp != b.timestamp) return a.timestamp < b.timestamp;
        return a.elevation < b.elevation;
    });

    return frames;
}

void FrameStorageManager::cleanup_old_frames(int max_frames_per_station) {
    log_info("Running cleanup, max_frames_per_station=" + std::to_string(max_frames_per_station));
    if (max_frames_per_station <= 0) return;

    sqlite3* cleanup_db = db_;
    if (!cleanup_db) return;

    // DB-driven cleanup: the SQLite index is the source of truth for what
    // frames exist, so we group/order from it instead of walking the whole
    // filesystem every time.
    std::lock_guard<std::mutex> lock(sqlite_write_mutex_);

    using Group = std::pair<std::string, std::string>;
    std::map<Group, std::vector<std::string>> timestamps_by_group;
    std::map<Group, std::map<std::string, int>> row_count_by_ts;

    {
        const char* sql = "SELECT station, product_name, timestamp FROM frames ORDER BY station, product_name, timestamp ASC;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(cleanup_db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            log_error("Cleanup: failed to prepare query: " + std::string(sqlite3_errmsg(cleanup_db)));
            return;
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            std::string station = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            std::string category = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            std::string ts = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
            Group group{station, category};
            auto& vec = timestamps_by_group[group];
            if (vec.empty() || vec.back() != ts) vec.push_back(ts);
            row_count_by_ts[group][ts]++;
        }
        sqlite3_finalize(stmt);
    }

    const char* del_sql = "DELETE FROM frames WHERE station = ? AND product_name = ? AND timestamp = ?;";
    sqlite3_stmt* del_stmt = nullptr;
    bool have_delete = sqlite3_prepare_v2(cleanup_db, del_sql, -1, &del_stmt, nullptr) == SQLITE_OK;

    size_t total_deleted_size = 0;
    int total_deleted_count = 0;

    for (const auto& [group, timestamps] : timestamps_by_group) {
        if (timestamps.size() <= (size_t)max_frames_per_station) continue;

        size_t num_to_delete = timestamps.size() - max_frames_per_station;
        log_info("Cleaning up " + std::to_string(num_to_delete) + " timestamps for " + group.first + "/" + group.second);

        for (size_t i = 0; i < num_to_delete; ++i) {
            const std::string& ts = timestamps[i];

            std::string ts_dir;
            {
                std::lock_guard<std::mutex> bpl(base_path_mutex_);
                ts_dir = base_path_ + "/" + group.first + "/" + group.second + "/" + ts;
            }

            size_t deleted_size = 0;
            std::error_code ec;
            try {
                if (fs::exists(ts_dir, ec)) {
                    for (const auto& entry : fs::recursive_directory_iterator(ts_dir, ec)) {
                        if (entry.is_regular_file(ec)) deleted_size += entry.file_size(ec);
                    }
                    fs::remove_all(ts_dir, ec);
                }
            } catch (const fs::filesystem_error&) {
                // Best-effort file removal; keep DB rows consistent regardless.
            }

            int deleted_count = 0;
            auto ts_it = row_count_by_ts[group].find(ts);
            if (ts_it != row_count_by_ts[group].end()) deleted_count = ts_it->second;

            if (have_delete) {
                sqlite3_reset(del_stmt);
                sqlite3_clear_bindings(del_stmt);
                sqlite3_bind_text(del_stmt, 1, group.first.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(del_stmt, 2, group.second.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(del_stmt, 3, ts.c_str(), -1, SQLITE_TRANSIENT);

                int rc = sqlite3_step(del_stmt);
                if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                    log_error("Cleanup: failed to delete frames from database: " + std::string(sqlite3_errmsg(cleanup_db)));
                }
            }

            total_deleted_size += deleted_size;
            total_deleted_count += deleted_count;
        }
    }

    if (del_stmt) sqlite3_finalize(del_stmt);

    {
        std::lock_guard<std::mutex> sl(stats_mutex_);
        total_disk_usage_ -= total_deleted_size;
        total_frame_count_ -= total_deleted_count;
    }
}

std::string FrameStorageManager::get_base_path() const {
    std::lock_guard<std::mutex> lock(base_path_mutex_);
    return base_path_;
}

void FrameStorageManager::set_base_path(const std::string& path) {
    std::lock_guard<std::mutex> lock(base_path_mutex_);
    base_path_ = path;
    ensure_directory_exists(base_path_);
}

size_t FrameStorageManager::get_total_disk_usage() const {
    return total_disk_usage_.load();
}

int FrameStorageManager::get_frame_count() const {
    return total_frame_count_.load();
}

} // namespace leveliii
