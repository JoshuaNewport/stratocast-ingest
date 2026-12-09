#pragma once

#include <string>
#include <memory>
#include <atomic>

namespace sci::core { class WebServer; }

namespace sci::l3 {

class BackgroundFrameFetcher;
class FrameStorageManager;
class AdminAPI;

class AdminServer {
public:
    explicit AdminServer(
        std::shared_ptr<BackgroundFrameFetcher> fetcher = nullptr,
        std::shared_ptr<FrameStorageManager> storage = nullptr,
        int port = 13481,
        const std::string& bind_host = "127.0.0.1"
    );

    ~AdminServer();

    void start();
    void stop();
    void shutdown_all();
    bool is_running() const { return is_running_; }
    
private:
    std::shared_ptr<BackgroundFrameFetcher> fetcher_;
    std::shared_ptr<FrameStorageManager> storage_;
    int port_;
    std::string bind_host_;
    std::atomic<bool> is_running_{false};
    std::unique_ptr<sci::core::WebServer> web_server_;
    std::unique_ptr<AdminAPI> api_;
};

} // namespace sci::l3
