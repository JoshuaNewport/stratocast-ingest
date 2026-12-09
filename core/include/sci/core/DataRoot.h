/**
 * DataRoot.h - where each ingest daemon keeps its data.
 *
 * Every daemon owns one directory, $SC_DATA_ROOT/<family>, where <family> is
 * "l2", "l3" or "mrms". SC_DATA_ROOT defaults to /srv/stratocast/data. A
 * --data-dir given on the command line always wins.
 */

#pragma once

#include <filesystem>
#include <string>

namespace sci::core {

/// Default parent of every daemon's data directory.
inline constexpr const char* kDefaultDataRoot = "/srv/stratocast/data";

/// $SC_DATA_ROOT if set and non-empty, otherwise kDefaultDataRoot.
std::filesystem::path data_root_base();

/// The data directory for `family`: `cli_override` when it is non-empty,
/// otherwise data_root_base() / family.
std::filesystem::path resolve_data_dir(const std::string& family,
                                       const std::string& cli_override = {});

} // namespace sci::core
