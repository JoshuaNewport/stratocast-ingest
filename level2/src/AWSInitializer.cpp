#include "sci/l2/AWSInitializer.h"

#include <chrono>
#include <iostream>

#include "sci/aws/S3.h"

namespace sci::l2 {

AWSInitializer& AWSInitializer::instance() {
    static AWSInitializer instance;
    return instance;
}

AWSInitializer::~AWSInitializer() { shutdown(); }

bool AWSInitializer::is_initialized() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return s3_client_ != nullptr;
}

std::shared_ptr<Aws::S3::S3Client> AWSInitializer::get_s3_client() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return s3_client_;
}

void AWSInitializer::initialize() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (s3_client_) return;

    const auto start = std::chrono::steady_clock::now();
    sdk_ = std::make_unique<sci::aws::SdkGuard>();

    sci::aws::ClientOptions options;
    options.connect_timeout_ms = 5000;
    options.request_timeout_ms = 5000;
    options.max_connections = 50;
    s3_client_ = sci::aws::make_public_s3_client(options);

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    std::cout << "⚡ AWS SDK (S3-only) initialized in " << elapsed_ms << "ms" << std::endl;
}

void AWSInitializer::shutdown() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!sdk_) return;
    s3_client_.reset();  // clients must go before the SDK
    sdk_.reset();
}

} // namespace sci::l2
