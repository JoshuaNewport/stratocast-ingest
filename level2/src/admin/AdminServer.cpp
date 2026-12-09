#include "sci/l2/admin/AdminServer.h"
#include "sci/core/WebServer.h"
#include "sci/l2/admin/AdminAPI.h"
#include "sci/l2/BackgroundFrameFetcher.h"
#include "sci/l2/FrameStorageManager.h"
#include <iostream>
#include <fstream>
#include <nlohmann/json.hpp>

namespace sci::l2 {

using json = nlohmann::json;

AdminServer::AdminServer(
    std::shared_ptr<BackgroundFrameFetcher> fetcher,
    std::shared_ptr<FrameStorageManager> storage,
    int port,
    const std::string& bind_host
) : fetcher_(fetcher), storage_(storage), port_(port), bind_host_(bind_host) {}

AdminServer::~AdminServer() {
    stop();
}

void AdminServer::start() {
    if (is_running_) return;

    is_running_ = true;
    web_server_ = std::make_unique<sci::core::WebServer>(
        bind_host_, port_, sci::core::WebServer::ParamMode::PathParams);
    api_ = std::make_unique<AdminAPI>(fetcher_, storage_);
    
    api_->register_routes(*web_server_);
    
    web_server_->start();
    std::cout << "📊 Admin panel started on http://" << bind_host_ << ":" << port_ << std::endl;
}

void AdminServer::stop() {
    if (!is_running_) return;
    
    is_running_ = false;
    if (web_server_) {
        web_server_->stop();
        web_server_.reset();
    }
    api_.reset();
}

void AdminServer::shutdown_all() {
    if (fetcher_) {
        std::cout << "🛑 Shutting down fetcher..." << std::endl;
        fetcher_->stop();
    }
    stop();
    std::cout << "✅ All services stopped" << std::endl;
}

} // namespace sci::l2
