#include "sci/core/BufferPool.h"

#include <iostream>

namespace sci::core {

BufferPool::BufferPool(size_t num_buffers, size_t buffer_size) : buffer_size_(buffer_size) {
    for (size_t i = 0; i < num_buffers; ++i) {
        auto buf = std::make_unique<std::vector<uint8_t>>();
        buf->reserve(buffer_size_);
        available_.push(buf.get());
        buffers_.push_back(std::move(buf));
    }
}

std::vector<uint8_t>* BufferPool::acquire() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (logging_enabled_) {
        std::cout << "📥 BufferPool: acquiring buffer (available: " << available_.size() 
                  << ", in_use: " << in_use_.size() << ")" << std::endl;
    }
    cv_.wait(lock, [this] { return !available_.empty() || stop_; });
    if (stop_ && available_.empty()) {
        if (logging_enabled_) {
            std::cout << "📥 BufferPool: acquisition failed (shutting down)" << std::endl;
        }
        return nullptr;
    }
    auto* buf = available_.front();
    available_.pop();
    in_use_.insert(buf);
    return buf;
}

void BufferPool::release(std::vector<uint8_t>* buffer) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer) {
        if (in_use_.find(buffer) == in_use_.end()) {
            if (logging_enabled_) {
                std::cerr << "⚠️  BufferPool: warning - double-release or untracked buffer release attempted" << std::endl;
            }
            return;
        }
        
        in_use_.erase(buffer);
        
        // Optimization: Shrink if buffer grew significantly beyond initial reservation
        // This reclaims memory after processing unusually large compressed frames
        if (buffer->capacity() > buffer_size_ * 2) {
            std::vector<uint8_t>().swap(*buffer);
            buffer->reserve(buffer_size_);
        } else {
            buffer->clear();
        }
        
        if (!stop_) {
            available_.push(buffer);
            if (logging_enabled_) {
                std::cout << "📤 BufferPool: released buffer (available: " << available_.size() 
                          << ", in_use: " << in_use_.size() << ")" << std::endl;
            }
            cv_.notify_one();
        } else {
            if (logging_enabled_) {
                std::cout << "📤 BufferPool: buffer dropped because pool is shut down" << std::endl;
            }
        }
    }
}

void BufferPool::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (logging_enabled_) {
            std::cout << "🛑 BufferPool: shutting down (outstanding: " << in_use_.size() << ")" << std::endl;
        }
        stop_ = true;
    }
    cv_.notify_all();
}

} // namespace sci::core
