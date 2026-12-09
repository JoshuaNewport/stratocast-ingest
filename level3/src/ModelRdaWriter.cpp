#include "sci/l3/ModelRdaWriter.h"
#include "sci/l3/ProductDatabase.h"
#include <cmath>
#include <cstring>
#include <sstream>
#include <iomanip>
#include <zlib.h>
#include <algorithm>

namespace sci::l3 {

void ModelRdaWriter::QuantizeGrid(const GridData& grid,
                                  uint8_t storage_bits,
                                  std::vector<uint16_t>& quantized) {
    quantized.clear();
    quantized.reserve(grid.values.size());
    
    float range = grid.value_max - grid.value_min;
    if (range <= 0.0f) range = 1.0f;
    
    uint32_t max_quant = (storage_bits == 16) ? 65535 : 255;
    
    for (double val : grid.values) {
        if (val < -999.0) {
            continue;
        }
        float normalized = (val - grid.value_min) / range;
        normalized = std::max(0.0f, std::min(1.0f, normalized));
        uint16_t quant = static_cast<uint16_t>(std::round(normalized * max_quant));
        quantized.push_back(quant);
    }
}

std::string ModelRdaWriter::CreateMetadata(const GridData& grid,
                                          uint32_t valid_count,
                                          uint8_t storage_bits) {
    std::stringstream ss;
    ss << "{";
    ss << "\"s\":\"" << grid.station_id << "\",";
    ss << "\"p\":\"" << grid.product_name << "\",";
    ss << "\"t\":\"" << grid.timestamp << "\",";
    ss << "\"f\":\"g\",";
    ss << "\"b\":" << (int)storage_bits << ",";
    ss << std::defaultfloat << std::setprecision(6);
    ss << "\"clat\":" << grid.center_lat << ",";
    ss << "\"clon\":" << grid.center_lon << ",";
    ss << "\"nlat\":" << grid.nlat << ",";
    ss << "\"nlon\":" << grid.nlon << ",";
    ss << "\"lat_min\":" << grid.lat_min << ",";
    ss << "\"lat_max\":" << grid.lat_max << ",";
    ss << "\"lon_min\":" << grid.lon_min << ",";
    ss << "\"lon_max\":" << grid.lon_max << ",";
    ss << "\"lat_spacing\":" << grid.lat_spacing << ",";
    ss << "\"lon_spacing\":" << grid.lon_spacing << ",";
    ss << "\"level_mb\":" << grid.level_mb << ",";
    ss << "\"v\":" << valid_count << ",";
    ss << "\"qmin\":" << grid.value_min << ",";
    ss << "\"qmax\":" << grid.value_max;
    ss << "}";
    return ss.str();
}

bool ModelRdaWriter::Write(const std::string& filename,
                          const GridData& grid,
                          bool compress_16bit) {
    if (grid.nlat == 0 || grid.nlon == 0 || grid.values.empty()) {
        return false;
    }
    
    uint8_t storage_bits = compress_16bit ? 16 : 8;
    
    std::vector<uint16_t> quantized;
    QuantizeGrid(grid, storage_bits, quantized);
    
    if (quantized.empty()) {
        return false;
    }
    
    uint32_t total_cells = grid.nlat * grid.nlon;
    uint32_t bitmask_size = (total_cells + 7) / 8;
    std::vector<uint8_t> bitmask(bitmask_size, 0);
    
    uint32_t cell_idx = 0;
    uint32_t quant_idx = 0;
    
    for (double val : grid.values) {
        if (cell_idx >= total_cells) break;
        
        if (val >= -999.0) {
            uint32_t byte_idx = cell_idx / 8;
            uint32_t bit_pos = 7 - (cell_idx % 8);
            bitmask[byte_idx] |= (1 << bit_pos);
        }
        cell_idx++;
    }
    
    uint32_t valid_count = static_cast<uint32_t>(quantized.size());
    uint32_t valid_data_size = (storage_bits == 16) ? valid_count * 2 : valid_count;
    
    std::string metadata = CreateMetadata(grid, valid_count, storage_bits);
    uint32_t metadata_size = static_cast<uint32_t>(metadata.size());
    
    std::vector<uint8_t> full_buffer;
    full_buffer.resize(4 + metadata_size + bitmask_size + valid_data_size);
    
    std::memcpy(full_buffer.data(), &metadata_size, 4);
    std::memcpy(full_buffer.data() + 4, metadata.data(), metadata_size);
    std::memcpy(full_buffer.data() + 4 + metadata_size, bitmask.data(), bitmask_size);
    
    if (storage_bits == 16) {
        std::memcpy(full_buffer.data() + 4 + metadata_size + bitmask_size, 
                   quantized.data(), valid_data_size);
    } else {
        std::vector<uint8_t> values8;
        values8.reserve(quantized.size());
        for (uint16_t v : quantized) {
            values8.push_back(static_cast<uint8_t>(v & 0xFF));
        }
        std::memcpy(full_buffer.data() + 4 + metadata_size + bitmask_size,
                   values8.data(), valid_data_size);
    }
    
    gzFile file = gzopen(filename.c_str(), "wb");
    if (!file) {
        return false;
    }
    
    int written = gzwrite(file, full_buffer.data(), static_cast<unsigned int>(full_buffer.size()));
    gzclose(file);
    
    return written == static_cast<int>(full_buffer.size());
}

} // namespace sci::l3
