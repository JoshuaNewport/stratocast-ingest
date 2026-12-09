#include "sci/core/WebServer.h"
#include "httplib.h"
#include <thread>
#include <atomic>
#include <iostream>

namespace sci::core {

namespace {

std::string after_last_slash(const std::string& path, bool allow_empty) {
    size_t last_slash = path.find_last_of('/');
    if (last_slash == std::string::npos) return "";
    if (!allow_empty && last_slash >= path.size() - 1) return "";
    return path.substr(last_slash + 1);
}

std::string extract_param(const httplib::Request& req, const std::string& method,
                          WebServer::ParamMode mode) {
    if (mode == WebServer::ParamMode::LastSegment) {
        return after_last_slash(req.path, /*allow_empty=*/false);
    }
    if (!req.path_params.empty()) return req.path_params.begin()->second;
    if (method == "DELETE") {
        // Handle cases where name is directly in path but not using :name
        return after_last_slash(req.path, /*allow_empty=*/true);
    }
    return "";
}

} // namespace

class WebServer::Impl {
public:
    httplib::Server server;
    std::unique_ptr<std::thread> thread;
    std::atomic<bool> running{false};
};

WebServer::WebServer(const std::string& host, int port, ParamMode param_mode)
    : pimpl_(std::make_unique<Impl>()), host_(host), port_(port), param_mode_(param_mode) {
    pimpl_->server.set_default_headers({
        {"Access-Control-Allow-Origin", "*"},
        {"Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS"},
        {"Access-Control-Allow-Headers", "Content-Type"}
    });

    pimpl_->server.Options(R"(/.*)", [](const httplib::Request&, httplib::Response& res) {
        res.status = 200;
    });
}

WebServer::~WebServer() {
    stop();
}

void WebServer::add_route(const std::string& method, const std::string& path,
                          RequestHandler handler) {
    const ParamMode mode = param_mode_;
    if (method == "GET") {
        pimpl_->server.Get(path, [handler, mode](const httplib::Request& req, httplib::Response& res) {
            std::string response = handler("", extract_param(req, "GET", mode));
            res.set_content(response, "application/json");
        });
    } else if (method == "POST") {
        pimpl_->server.Post(path, [handler, mode](const httplib::Request& req, httplib::Response& res) {
            std::string response = handler(req.body, extract_param(req, "POST", mode));
            res.set_content(response, "application/json");
        });
    } else if (method == "DELETE") {
        pimpl_->server.Delete(path, [handler, mode](const httplib::Request& req, httplib::Response& res) {
            std::string response = handler(req.body, extract_param(req, "DELETE", mode));
            res.set_content(response, "application/json");
        });
    }
}

void WebServer::start() {
    if (pimpl_->running) return;

    pimpl_->running = true;
    pimpl_->thread = std::make_unique<std::thread>([this]() {
        pimpl_->server.listen(host_.c_str(), port_);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void WebServer::stop() {
    if (!pimpl_->running) return;

    pimpl_->running = false;
    pimpl_->server.stop();
    if (pimpl_->thread && pimpl_->thread->joinable()) {
        pimpl_->thread->join();
    }
}

bool WebServer::is_running() const {
    return pimpl_->running;
}

} // namespace sci::core
