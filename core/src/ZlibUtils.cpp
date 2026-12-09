#include "sci/core/ZlibUtils.h"
#include <zlib.h>
#include <iostream>
#include <cstring>

namespace sci::core {
namespace ZlibUtils {

std::vector<uint8_t> gzip_compress(const uint8_t* data, size_t data_size, int level) {
    std::vector<uint8_t> compressed;
    if (data_size == 0) return compressed;

    if (level < 0) level = 0;
    if (level > 9) level = 9;

    // Reuse one deflate stream per thread; deflateInit2/End are expensive
    // (window + dictionary allocation) and are called for every frame write.
    thread_local z_stream stream{};
    thread_local int init_level = -1;
    if (init_level != level) {
        if (init_level >= 0) deflateEnd(&stream);
        stream = z_stream{};
        stream.zalloc = Z_NULL;
        stream.zfree = Z_NULL;
        stream.opaque = Z_NULL;
        if (deflateInit2(&stream, level, Z_DEFLATED,
                         15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            init_level = -1;
            return compressed;
        }
        init_level = level;
    } else {
        deflateReset(&stream);
    }

    thread_local std::vector<uint8_t> out_buffer(65536);

    stream.avail_in = (uInt)data_size;
    stream.next_in = const_cast<uint8_t*>(data);
    
    compressed.reserve(data_size / 2);
    
    int ret;
    do {
        stream.avail_out = (uInt)out_buffer.size();
        stream.next_out = out_buffer.data();
        ret = deflate(&stream, Z_FINISH);
        size_t have = out_buffer.size() - stream.avail_out;
        compressed.insert(compressed.end(), out_buffer.begin(), out_buffer.begin() + have);
    } while (ret == Z_OK);

    // The thread-local stream is reset (deflateReset) on the next call.
    return (ret == Z_STREAM_END) ? compressed : std::vector<uint8_t>();
}

std::vector<uint8_t> gzip_decompress(const uint8_t* data, size_t data_size) {
    std::vector<uint8_t> decompressed;
    if (data_size == 0) return decompressed;

    z_stream stream{};
    stream.zalloc = Z_NULL;
    stream.zfree = Z_NULL;
    stream.opaque = Z_NULL;
    
    if (inflateInit2(&stream, 15 + 16) != Z_OK) {
        return decompressed;
    }
    
    stream.avail_in = (uInt)data_size;
    stream.next_in = const_cast<uint8_t*>(data);
    
    const size_t chunk_size = 65536;
    std::vector<uint8_t> out_buffer(chunk_size);
    decompressed.reserve(data_size * 4);
    
    int ret;
    do {
        stream.avail_out = (uInt)chunk_size;
        stream.next_out = out_buffer.data();
        ret = inflate(&stream, Z_NO_FLUSH);
        if (ret == Z_STREAM_ERROR || ret == Z_DATA_ERROR || ret == Z_MEM_ERROR) {
            inflateEnd(&stream);
            return std::vector<uint8_t>();
        }
        size_t have = chunk_size - stream.avail_out;
        if (decompressed.size() + have > decompressed.capacity()) {
            decompressed.reserve(decompressed.capacity() * 2);
        }
        decompressed.insert(decompressed.end(), out_buffer.begin(), out_buffer.begin() + have);
    } while (ret == Z_OK);
    
    inflateEnd(&stream);
    return (ret == Z_STREAM_END) ? decompressed : std::vector<uint8_t>();
}

} // namespace ZlibUtils
} // namespace sci::core
