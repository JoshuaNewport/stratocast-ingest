/**
 * ZlibUtils.h - gzip helpers shared by every ingest family.
 *
 * gzip_compress keeps one deflate stream per thread and resets it between
 * calls (deflateInit2/deflateEnd are expensive). Output is identical to a
 * freshly initialised stream at the same level. Level II has always written
 * at Z_BEST_COMPRESSION and passes kGzipBestCompression; Level III uses the
 * default level 6.
 */

#pragma once

#include <vector>
#include <cstdint>
#include <cstddef>

namespace sci::core {
namespace ZlibUtils {

constexpr int kGzipDefaultCompression = 6;
constexpr int kGzipBestCompression = 9;

std::vector<uint8_t> gzip_compress(const uint8_t* data, size_t data_size, int level = 6);
std::vector<uint8_t> gzip_decompress(const uint8_t* data, size_t data_size);

} // namespace ZlibUtils
} // namespace sci::core
