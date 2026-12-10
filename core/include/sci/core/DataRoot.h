/**
 * DataRoot.h - where each ingest daemon keeps its data.
 *
 * Every daemon owns one directory, $SC_DATA_ROOT/<family>, where <family> is
 * "l2", "l3" or "mrms". A --data-dir given on the command line always wins.
 * Without SC_DATA_ROOT the base is /srv/stratocast/data when this user can
 * write it (or create it), otherwise $XDG_DATA_HOME/stratocast-ingest
 * (~/.local/share/stratocast-ingest). An explicit SC_DATA_ROOT or --data-dir is
 * used as given and never falls back.
 *
 * A daemon marks its directory with a ".owner" file naming its family and
 * refuses to start on a directory that belongs to another daemon, that lies
 * inside another daemon's directory, or that contains one. This keeps the
 * per-family cleanup passes from ever walking into someone else's data.
 */

#pragma once

#include <filesystem>
#include <string>

namespace sci::core {

/// Default parent of every daemon's data directory.
inline constexpr const char* kDefaultDataRoot = "/srv/stratocast/data";

/// Per-user fallback: $XDG_DATA_HOME/stratocast-ingest if XDG_DATA_HOME is an
/// absolute path, otherwise $HOME/.local/share/stratocast-ingest. Empty if
/// neither variable is usable.
std::filesystem::path user_data_root();

/// True if this user can write `dir`, or create it under its nearest
/// existing ancestor.
bool is_writable_or_creatable(const std::filesystem::path& dir);

/// $SC_DATA_ROOT if set and non-empty; otherwise kDefaultDataRoot if it is
/// writable or creatable; otherwise user_data_root() (kDefaultDataRoot if
/// that is empty).
std::filesystem::path data_root_base();

/// One line saying where the data directory for `cli_override` comes from,
/// for the startup log, e.g. "from SC_DATA_ROOT".
std::string data_dir_source(const std::string& cli_override = {});

/// The data directory for `family`: `cli_override` when it is non-empty,
/// otherwise data_root_base() / family.
std::filesystem::path resolve_data_dir(const std::string& family,
                                       const std::string& cli_override = {});

/// Name of the ownership marker written into each data directory.
inline constexpr const char* kOwnerFileName = ".owner";

/// How many directory levels below a root are searched for a nested root.
inline constexpr int kNestedRootSearchDepth = 2;

/// True if `dir` holds an ownership marker, i.e. it is some daemon's root.
bool is_data_root(const std::filesystem::path& dir);

/// Owner named by `dir`/.owner, or an empty string if there is none.
std::string read_data_root_owner(const std::filesystem::path& dir);

/// Creates `root` if needed and claims it for `owner` ("l2", "l3", "mrms").
/// Fails (returns false, fills `error`) when:
///   - root/.owner names a different owner;
///   - an ancestor directory of root is already a data root;
///   - a data root exists up to kNestedRootSearchDepth levels below root.
/// On success root/.owner exists and names `owner`.
bool claim_data_root(const std::filesystem::path& root, const std::string& owner,
                     std::string* error = nullptr);

} // namespace sci::core
