/**
 * WebServer.h - Pure C++ HTTP server abstraction
 *
 * Provides a lightweight wrapper around httplib for serving HTTP endpoints.
 * Hides implementation details and provides a clean interface for route
 * registration. Shared by the Level II and Level III admin servers.
 */

#pragma once

#include <string>
#include <functional>
#include <memory>

namespace sci::core {

class WebServer {
public:
    using RequestHandler = std::function<std::string(const std::string& body, const std::string& param)>;

    /// How the `param` argument handed to a RequestHandler is derived.
    enum class ParamMode {
        /// Level II: the first httplib path parameter (":name") for GET/POST;
        /// DELETE falls back to the text after the last '/' when the route
        /// has no path parameter.
        PathParams,
        /// Level III: the text after the last '/' of the request path, for
        /// every method (empty when the path ends in '/').
        LastSegment,
    };

    explicit WebServer(const std::string& host = "127.0.0.1", int port = 13480,
                       ParamMode param_mode = ParamMode::PathParams);
    ~WebServer();

    void add_route(const std::string& method, const std::string& path,
                   RequestHandler handler);

    void start();
    void stop();
    bool is_running() const;

    const std::string& host() const { return host_; }
    int port() const { return port_; }

private:
    class Impl;
    std::unique_ptr<Impl> pimpl_;

    std::string host_;
    int port_;
    ParamMode param_mode_;
};

} // namespace sci::core
