/**
 * AWSInitializer.h - Level II's process-wide S3 client.
 *
 * Thin singleton over the shared sci::aws library: initialize() takes an SDK
 * reference (sci::aws::SdkGuard) and builds one anonymous S3 client for the
 * public Level II bucket; shutdown() releases both.
 */

#pragma once

#include <memory>
#include <mutex>

#include <aws/s3/S3Client.h>

#include "sci/aws/Sdk.h"

namespace sci::l2 {

class AWSInitializer {
public:
    static AWSInitializer& instance();

    bool is_initialized() const;
    std::shared_ptr<Aws::S3::S3Client> get_s3_client() const;

    void initialize();
    void initialize_async() { initialize(); }
    void shutdown();

    ~AWSInitializer();

private:
    AWSInitializer() = default;

    mutable std::mutex state_mutex_;
    std::unique_ptr<sci::aws::SdkGuard> sdk_;
    std::shared_ptr<Aws::S3::S3Client> s3_client_;
};

} // namespace sci::l2
