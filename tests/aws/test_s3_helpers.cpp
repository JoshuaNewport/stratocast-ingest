// Offline checks for the shared sci::aws library: SDK reference counting and
// client construction. Nothing here touches the network.
#include "sci/aws/S3.h"
#include "sci/aws/Sdk.h"

#include <cassert>
#include <iostream>

int main() {
    assert(!sci::aws::SdkGuard::active());
    {
        sci::aws::SdkGuard outer;
        assert(sci::aws::SdkGuard::active());
        {
            sci::aws::SdkGuard inner;  // second reference: no re-init
            assert(sci::aws::SdkGuard::active());
        }
        assert(sci::aws::SdkGuard::active());  // still held by outer

        sci::aws::ClientOptions options;
        options.max_connections = 7;
        options.request_timeout_ms = 1234;
        const auto config = sci::aws::make_client_config(options);
        assert(config.maxConnections == 7);
        assert(config.requestTimeoutMs == 1234);
        assert(config.region == sci::aws::kRegion);

        auto client = sci::aws::make_public_s3_client(options);
        assert(client != nullptr);
    }
    assert(!sci::aws::SdkGuard::active());

    assert(sci::aws::s3_uri("bucket", "a/b.gz") == "s3://bucket/a/b.gz");
    std::cout << "sci::aws helpers OK" << std::endl;
    return 0;
}
