#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <aws/core/client/ClientConfiguration.h>
#include <aws/s3/S3Client.h>

#include "sci/aws/Buckets.h"

namespace sci::aws {

/// Connection settings shared by every client the daemons create.
struct ClientOptions {
    std::string region = kRegion;
    long connect_timeout_ms = 10000;
    long request_timeout_ms = 30000;
    unsigned max_connections = 64;
    bool tcp_keep_alive = true;
};

/// ClientConfiguration for `options` (also used for the Level III SQS client).
Aws::Client::ClientConfiguration make_client_config(const ClientOptions& options = {});

/// Anonymous, unsigned-payload S3 client for the public NOAA buckets.
std::shared_ptr<Aws::S3::S3Client> make_public_s3_client(const ClientOptions& options = {});

struct ObjectInfo {
    std::string key;
    std::int64_t size = 0;
    std::chrono::system_clock::time_point last_modified;
};

struct ListOptions {
    std::string start_after;  // only keys after this one (first page only)
    std::string delimiter;    // "/" to collect common prefixes
    int max_pages = 10;       // 1000 keys per page
};

struct ListResult {
    bool ok = false;
    std::string error;
    std::vector<ObjectInfo> objects;          // in key order
    std::vector<std::string> common_prefixes; // with a delimiter only
    int pages = 0;                            // ListObjectsV2 requests made
};

/// ListObjectsV2 across continuation pages.
ListResult list_objects(Aws::S3::S3Client& client, const std::string& bucket,
                        const std::string& prefix, const ListOptions& options = {});

struct GetOptions {
    /// Inclusive byte range [first, last]; whole object when unset.
    std::optional<std::pair<std::uint64_t, std::uint64_t>> range;
    /// Polled between body chunks; returning true abandons the download.
    std::function<bool()> should_stop;
};

/// GetObject into `out` (replaced). Returns false on a request failure, an
/// abandoned download or a short byte range; `error` then says why. A
/// successful request for an empty object returns true with `out` empty.
bool get_object(Aws::S3::S3Client& client, const std::string& bucket,
                const std::string& key, std::vector<std::uint8_t>& out,
                std::string* error = nullptr, const GetOptions& options = {});
bool get_object(Aws::S3::S3Client& client, const std::string& bucket,
                const std::string& key, std::string& out,
                std::string* error = nullptr, const GetOptions& options = {});

/// "unidata-nexrad-level2" + "a/b" -> "s3://unidata-nexrad-level2/a/b", for logs.
std::string s3_uri(const std::string& bucket, const std::string& key);

} // namespace sci::aws
