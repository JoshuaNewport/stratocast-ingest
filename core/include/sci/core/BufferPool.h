#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <vector>

namespace sci::core {

/**
 * BufferPool - Pre-allocated memory for high-throughput data processing
 */
class BufferPool {
public:
    explicit BufferPool(size_t num_buffers, size_t buffer_size);
    std::vector<uint8_t>* acquire();
    void release(std::vector<uint8_t>* buffer);

    /**
     * @brief Shut down the buffer pool.
     * 
     * Wakes up all waiting threads. Subsequent calls to acquire() will return nullptr.
     */
    void shutdown();

    /**
     * @brief Check if the buffer pool has been shut down.
     */
    bool is_shutdown() const { return stop_; }

    /**
     * @brief Set whether logging is enabled for this buffer pool.
     */
    void set_logging_enabled(bool enabled) { logging_enabled_.store(enabled); }

    /**
     * @brief Get statistics for the buffer pool.
     */
    size_t total_buffers() const { return buffers_.size(); }
    size_t available_buffers() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return available_.size();
    }
    size_t buffer_size() const { return buffer_size_; }

private:
    size_t buffer_size_;
    std::vector<std::unique_ptr<std::vector<uint8_t>>> buffers_;
    std::queue<std::vector<uint8_t>*> available_;
    std::set<std::vector<uint8_t>*> in_use_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> logging_enabled_{false};
};

/**
 * ScopedBuffer - RAII wrapper for BufferPool
 */
class ScopedBuffer {
public:
    explicit ScopedBuffer(std::shared_ptr<BufferPool> pool) 
        : pool_(std::move(pool)), buffer_(pool_ ? pool_->acquire() : nullptr) {}
    
    ~ScopedBuffer() {
        release_buffer();
    }
    
    void reset() {
        release_buffer();
    }
    
    // Non-copyable
    ScopedBuffer(const ScopedBuffer&) = delete;
    ScopedBuffer& operator=(const ScopedBuffer&) = delete;
    
    // Movable
    ScopedBuffer(ScopedBuffer&& other) noexcept 
        : pool_(std::move(other.pool_)), buffer_(other.buffer_) {
        other.buffer_ = nullptr;
    }
    
    ScopedBuffer& operator=(ScopedBuffer&& other) noexcept {
        if (this != &other) {
            release_buffer();
            pool_ = std::move(other.pool_);
            buffer_ = other.buffer_;
            other.buffer_ = nullptr;
        }
        return *this;
    }
    
    std::vector<uint8_t>& operator*() { return *buffer_; }
    const std::vector<uint8_t>& operator*() const { return *buffer_; }
    std::vector<uint8_t>* operator->() { return buffer_; }
    const std::vector<uint8_t>* operator->() const { return buffer_; }
    std::vector<uint8_t>* get() { return buffer_; }
    bool valid() const { return buffer_ != nullptr; }

private:
    std::shared_ptr<BufferPool> pool_;
    std::vector<uint8_t>* buffer_;
    
    void release_buffer() {
        if (pool_ && buffer_) {
            pool_->release(buffer_);
            buffer_ = nullptr;
        }
    }
};

} // namespace sci::core
