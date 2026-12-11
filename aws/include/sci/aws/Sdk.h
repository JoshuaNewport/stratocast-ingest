#pragma once

namespace sci::aws {

/**
 * SdkGuard - reference-counted AWS SDK lifetime.
 *
 * Aws::InitAPI runs when the first guard is constructed and Aws::ShutdownAPI
 * when the last one is destroyed, so a daemon's main() and any library code
 * that needs the SDK can each hold a guard without coordinating. Every S3/SQS
 * client must be destroyed before the last guard goes away.
 */
class SdkGuard {
public:
    SdkGuard();
    ~SdkGuard();

    SdkGuard(const SdkGuard&) = delete;
    SdkGuard& operator=(const SdkGuard&) = delete;

    /// True while at least one guard is alive.
    static bool active();
};

} // namespace sci::aws
