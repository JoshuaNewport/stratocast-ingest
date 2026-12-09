/**
 * Env.h - environment variables with a deprecated fallback name.
 *
 * Every daemon reads SC_<FAMILY>_* variables (SC_L2_, SC_L3_, SC_MRMS_). The
 * names used before the merge (NEXRAD_*, MRMS_*, ...) are still honoured when
 * the new name is not set, with a one-time deprecation warning on stderr.
 */

#pragma once

namespace sci::core {

/// Returns getenv(name) if `name` is set (even to an empty string);
/// otherwise getenv(legacy_name), printing a deprecation warning the first
/// time each legacy name is used. Returns nullptr when neither is set, so
/// "is it set?" checks behave exactly as with std::getenv.
const char* getenv_compat(const char* name, const char* legacy_name);

} // namespace sci::core
