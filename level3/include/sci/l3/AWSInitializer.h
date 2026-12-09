#pragma once

#include <aws/core/Aws.h>
#include <memory>

namespace sci::l3 {

/**
 * @class AWSInitializer
 * @brief RAII wrapper for AWS SDK initialization and shutdown.
 */
class AWSInitializer {
public:
    AWSInitializer();
    ~AWSInitializer();

    // Prevent copying
    AWSInitializer(const AWSInitializer&) = delete;
    AWSInitializer& operator=(const AWSInitializer&) = delete;

private:
    Aws::SDKOptions options_;
};

} // namespace sci::l3
