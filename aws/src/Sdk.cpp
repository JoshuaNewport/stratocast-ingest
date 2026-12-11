#include "sci/aws/Sdk.h"

#include <mutex>

#include <aws/core/Aws.h>

namespace sci::aws {
namespace {

std::mutex g_mutex;
int g_refs = 0;
Aws::SDKOptions g_options;

} // namespace

SdkGuard::SdkGuard() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_refs++ == 0) {
        g_options = Aws::SDKOptions{};
        g_options.loggingOptions.logLevel = Aws::Utils::Logging::LogLevel::Off;
        Aws::InitAPI(g_options);
    }
}

SdkGuard::~SdkGuard() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (--g_refs == 0) {
        Aws::ShutdownAPI(g_options);
    }
}

bool SdkGuard::active() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_refs > 0;
}

} // namespace sci::aws
