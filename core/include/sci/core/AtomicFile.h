/**
 * AtomicFile.h - publish files with "write to a temporary, then rename".
 *
 * Readers (the StratoCast client, the HTTP servers, cleanup passes) only ever
 * see either the previous complete file or the new complete file, never a
 * partially written one. The temporary lives next to the destination
 * ("<name>.tmp") so the final rename stays on one filesystem and is atomic.
 *
 * Taken from the Level III FrameStorageManager precipitation-type writer.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>

namespace sci::core {

/// Temporary path used while publishing `final_path`.
std::filesystem::path atomic_temp_path(const std::filesystem::path& final_path);

/// Calls `writer(temp_path)`; if it returns true, renames the temporary over
/// `final_path`. On any failure the temporary is removed, `error` (if given)
/// receives a description, and false is returned. The parent directory must
/// already exist.
bool atomic_publish(const std::filesystem::path& final_path,
                    const std::function<bool(const std::filesystem::path& temp_path)>& writer,
                    std::string* error = nullptr);

/// Writes `size` bytes from `data` to `final_path` atomically.
bool atomic_write_file(const std::filesystem::path& final_path,
                       const void* data, std::size_t size,
                       std::string* error = nullptr);

} // namespace sci::core
