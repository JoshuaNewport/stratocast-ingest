#include "sci/l3/RdaWriter.h"
#include "sci/l3/ProductDatabase.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <cmath>
#include <cstring>
#include <zlib.h>

namespace sci::l3 {

struct QuantRange {
    float min;
    float max;
};

static int GetSourceBitDepth(int16_t product_code) {
    switch (product_code) {
        case 78:   // N1P - 1-hour Rainfall (4-bit)
        case 79:   // N3P - 3-hour Rainfall (4-bit)
        case 80:   // NTP - Storm Total Rainfall (4-bit)
            return 4;
        case 165:  // DHC - Hydrometeor Classification (4-bit)
        case 82:   // SPD - Supplemental Precip (4-bit)
        case 166:  // ML - Melting Layer (4-bit)
        default:
            return 8;
    }
}

static QuantRange GetQuantRange(int16_t product_code) {
    const char* category = GetProductCategory(product_code);
    
    // Digital products are linear over levels 0..255: value(level) = qmin + (level/255)*(qmax-qmin)
    if (strcmp(category, "velocity") == 0 || strcmp(category, "super_res_velocity") == 0 ||
        strcmp(category, "digital_velocity") == 0 || strcmp(category, "digital_velocity_long") == 0) {
        // velocity (m/s) = (level - 129) * 0.5  =>  level 0 -> -64.5, level 255 -> +63.0
        return {-64.5f, 63.0f};
    } else if (strcmp(category, "spectrum_width") == 0 ||
               strcmp(category, "super_res_spectrum_width") == 0) {
        return {0.0f, 64.0f};
    } else if (strcmp(category, "digital_reflectivity") == 0 ||
               strcmp(category, "digital_reflectivity_long") == 0) {
        // reflectivity (dBZ) = (level - 2) * 0.5 - 32.0  =>  level 0 -> -33.0, level 255 -> +94.5
        return {-33.0f, 94.5f};
    } else if (strcmp(category, "differential_reflectivity") == 0) {
        return {-8.0f, 8.0f};
    } else if (strcmp(category, "specific_differential_phase") == 0) {
        return {0.0f, 360.0f};
    } else if (strcmp(category, "correlation_coefficient") == 0) {
        return {0.0f, 1.1f};
    } else if (strcmp(category, "echo_tops") == 0) {
        return {0.0f, 230.0f};
    } else if (strcmp(category, "hydrometeor_classification") == 0) {
        return {0.0f, 10.0f};
    } else if (strcmp(category, "vil") == 0) {
        // Fallback only: Digital VIL frames carry their own 16-bit range
        // (0.01 kg/m^2 steps) from the parser.
        return {0.0f, 100.0f};
    } else if (strcmp(category, "precipitation") == 0 || 
               strcmp(category, "digital_acc_array") == 0 ||
               strcmp(category, "one_hour_acc") == 0 ||
               strcmp(category, "one_hour_rain_acc") == 0) {
        // OHA/DAA/N1P (One-Hour): 0.01 inches per level for digital (8-bit), 0.01 inches for legacy 4-bit
        // For 8-bit: range is 0.0 to 2.53 inches
        // For 4-bit legacy (N1P): range is 0.0 to 0.14 inches
        // Return 8-bit range; 4-bit will override from parser
        return {0.0f, 2.55f};
    } else if (strcmp(category, "digital_storm_total_acc") == 0 ||
               strcmp(category, "three_hour_rain_acc") == 0 ||
               strcmp(category, "storm_total_acc") == 0) {
        // Default for DTA/DSP/N3P/NTP (Storm Total) uses appropriate scaling
        // For legacy 4-bit products (N1P/N3P/NTP), range is 0.0-0.14 inches
        // For digital products (DSP/DTA): 0.1 inches per level = 0.0-25.5 inches
        return {0.0f, 25.5f};
    }
    // Default: reflectivity
    return {-33.0f, 94.5f};
}

bool RdaWriter::Write(const std::string& filename, const RadarFrame& frame) {
    if (frame.ray_count == 0 || frame.gate_count == 0 || frame.data.empty()) {
        return false;
    }
    
    uint32_t total_bins = frame.ray_count * frame.gate_count;
    if (frame.data.size() < total_bins) {
        return false;
    }
    
    // 1. Calculate bitmask and valid points
    uint32_t bitmask_size = (total_bins + 7) / 8;
    std::vector<uint8_t> bitmask(bitmask_size, 0);
    
    std::vector<uint8_t> valid_values8;
    std::vector<uint16_t> valid_values16;
    
    if (frame.storage_bits == 16) {
        valid_values16.reserve(total_bins / 2);
    } else {
        valid_values8.reserve(total_bins / 2);
    }

    for (uint32_t i = 0; i < total_bins; ++i) {
        if (frame.data[i] > 1) { // Level 0 (below threshold) and 1 (range folded) are flags, not data
            uint32_t byte_idx = i / 8;
            uint32_t bit_pos = 7 - (i % 8);
            bitmask[byte_idx] |= (1 << bit_pos);
            if (frame.storage_bits == 16) {
                // Scale up source data to 16-bit range based on source bit depth
                uint16_t val = frame.data[i];
                int src_bits = GetSourceBitDepth(frame.product_code);
                
                if (frame.native16) {
                    // Already 16-bit levels from the parser.
                } else if (src_bits == 4 && val <= 15) {
                    // 4-bit: scale 0-15 to 0-65535 (multiply by 4369 or similar)
                    val = static_cast<uint16_t>(val * 4369.0f / 15.0f);
                } else if (src_bits == 8 && val <= 255) {
                    // 8-bit: scale 0-255 to 0-65535 (multiply by 257)
                    val = val * 257;
                }
                valid_values16.push_back(val);
            } else {
                valid_values8.push_back(static_cast<uint8_t>(frame.data[i]));
            }
        }
    }

    uint32_t valid_count = (frame.storage_bits == 16) ? static_cast<uint32_t>(valid_values16.size()) : static_cast<uint32_t>(valid_values8.size());
    uint32_t valid_data_size = (frame.storage_bits == 16) ? valid_count * 2 : valid_count;

    // 2. Create Metadata JSON
    std::string metadata = CreateMetadataJson(frame, valid_count);
    uint32_t metadata_size = static_cast<uint32_t>(metadata.size());

    // 3. Prepare full buffer for compression
    std::vector<uint8_t> full_buffer;
    full_buffer.resize(4 + metadata_size + bitmask_size + valid_data_size);

    std::memcpy(full_buffer.data(), &metadata_size, 4);
    std::memcpy(full_buffer.data() + 4, metadata.data(), metadata_size);
    std::memcpy(full_buffer.data() + 4 + metadata_size, bitmask.data(), bitmask_size);
    
    if (frame.storage_bits == 16) {
        std::memcpy(full_buffer.data() + 4 + metadata_size + bitmask_size, valid_values16.data(), valid_data_size);
    } else {
        std::memcpy(full_buffer.data() + 4 + metadata_size + bitmask_size, valid_values8.data(), valid_data_size);
    }

    // 4. Gzip Compress
    gzFile file = gzopen(filename.c_str(), "wb");
    if (!file) {
        return false;
    }

    int written = gzwrite(file, full_buffer.data(), static_cast<unsigned int>(full_buffer.size()));
    gzclose(file);

    return written == static_cast<int>(full_buffer.size());
}

bool RdaWriter::WriteFeature(const std::string& filename, const FeatureFrame& frame) {
    using json = nlohmann::json;

    json metadata = {
        {"s", frame.station_id},
        {"pc", frame.product_code},
        {"p", frame.product_name},
        {"t", frame.timestamp},
        {"e", frame.elevation},
        {"f", "v"},
        {"lat", frame.latitude},
        {"lon", frame.longitude}
    };

    json features = json::array();
    for (const auto& item : frame.features) {
        json points = json::array();
        for (const auto& point : item.points) {
            points.push_back({point.first, point.second});
        }
        features.push_back({
            {"packet", item.packet_code},
            {"kind", item.kind},
            {"i", item.i},
            {"j", item.j},
            {"radius", item.radius},
            {"points", points},
            {"attributes", item.attributes},
            {"text", item.text}
        });
    }

    json payload = {
        {"features", features},
        {"text_lines", frame.text_lines}
    };

    const std::string metadata_text = metadata.dump();
    const std::string payload_text = payload.dump();
    const uint32_t metadata_size = static_cast<uint32_t>(metadata_text.size());
    const uint32_t payload_size = static_cast<uint32_t>(payload_text.size());

    std::vector<uint8_t> full_buffer(4 + metadata_size + 4 + payload_size);
    std::memcpy(full_buffer.data(), &metadata_size, 4);
    std::memcpy(full_buffer.data() + 4, metadata_text.data(), metadata_size);
    std::memcpy(full_buffer.data() + 4 + metadata_size, &payload_size, 4);
    std::memcpy(full_buffer.data() + 8 + metadata_size, payload_text.data(), payload_size);

    gzFile file = gzopen(filename.c_str(), "wb");
    if (!file) return false;
    const int written = gzwrite(file, full_buffer.data(),
                                static_cast<unsigned int>(full_buffer.size()));
    gzclose(file);
    return written == static_cast<int>(full_buffer.size());
}

std::string RdaWriter::CreateMetadataJson(const RadarFrame& frame, uint32_t valid_count) {
    QuantRange qr = GetQuantRange(frame.product_code);
    
    // Override with frame-specific quantization if provided
    if (frame.qmax > frame.qmin) {
        qr.min = frame.qmin;
        qr.max = frame.qmax;
    }
    
    std::stringstream ss;
    ss << "{";
    ss << "\"s\":\"" << frame.station_id << "\",";
    ss << "\"p\":\"" << GetProductCategory(frame.product_code) << "\",";
    ss << "\"t\":\"" << frame.timestamp << "\",";
    ss << "\"e\":" << std::fixed << std::setprecision(2) << frame.elevation << ",";
    // Gate spacing and first-gate range must retain the full source precision.
    // Super-resolution reflectivity uses 0.25 km spacing that is not exactly
    // representable at two decimals; truncating it here shifts the overlay by
    // many consensus cells at the far edge of the radar.
    ss << std::defaultfloat << std::setprecision(9);
    ss << "\"f\":\"b\",";
    ss << "\"b\":" << (int)frame.storage_bits << ",";
    ss << "\"r\":" << frame.ray_count << ",";
    ss << "\"g\":" << frame.gate_count << ",";
    ss << "\"gs\":" << frame.gate_spacing << ",";
    ss << "\"fg\":" << frame.first_gate_dist << ",";
    ss << "\"v\":" << valid_count << ",";
    ss << "\"qmin\":" << qr.min << ",";
    ss << "\"qmax\":" << qr.max;
    ss << "}";
    return ss.str();
}

bool RdaWriter::Write(const std::string& filename, const ModelFrame& frame) {
    if (frame.nlat == 0 || frame.nlon == 0 || frame.data.empty()) {
        return false;
    }
    
    uint32_t total_cells = frame.nlat * frame.nlon;
    if (frame.data.size() < total_cells) {
        return false;
    }
    
    uint32_t bitmask_size = (total_cells + 7) / 8;
    std::vector<uint8_t> bitmask(bitmask_size, 0);
    
    std::vector<uint8_t> valid_values8;
    std::vector<uint16_t> valid_values16;
    
    if (frame.storage_bits == 16) {
        valid_values16.reserve(total_cells / 2);
    } else {
        valid_values8.reserve(total_cells / 2);
    }

    for (uint32_t i = 0; i < total_cells; ++i) {
        if (frame.data[i] > 1) {
            uint32_t byte_idx = i / 8;
            uint32_t bit_pos = 7 - (i % 8);
            bitmask[byte_idx] |= (1 << bit_pos);
            if (frame.storage_bits == 16) {
                uint16_t val = frame.data[i];
                int src_bits = 8;
                if (src_bits == 8 && val <= 255) {
                    val = val * 257;
                }
                valid_values16.push_back(val);
            } else {
                valid_values8.push_back(static_cast<uint8_t>(frame.data[i]));
            }
        }
    }

    uint32_t valid_count = (frame.storage_bits == 16) ? static_cast<uint32_t>(valid_values16.size()) : static_cast<uint32_t>(valid_values8.size());
    uint32_t valid_data_size = (frame.storage_bits == 16) ? valid_count * 2 : valid_count;

    std::string metadata = CreateMetadataJson(frame, valid_count);
    uint32_t metadata_size = static_cast<uint32_t>(metadata.size());

    std::vector<uint8_t> full_buffer;
    full_buffer.resize(4 + metadata_size + bitmask_size + valid_data_size);

    std::memcpy(full_buffer.data(), &metadata_size, 4);
    std::memcpy(full_buffer.data() + 4, metadata.data(), metadata_size);
    std::memcpy(full_buffer.data() + 4 + metadata_size, bitmask.data(), bitmask_size);
    
    if (frame.storage_bits == 16) {
        std::memcpy(full_buffer.data() + 4 + metadata_size + bitmask_size, valid_values16.data(), valid_data_size);
    } else {
        std::memcpy(full_buffer.data() + 4 + metadata_size + bitmask_size, valid_values8.data(), valid_data_size);
    }

    gzFile file = gzopen(filename.c_str(), "wb");
    if (!file) {
        return false;
    }

    int written = gzwrite(file, full_buffer.data(), static_cast<unsigned int>(full_buffer.size()));
    gzclose(file);

    return written == static_cast<int>(full_buffer.size());
}

std::string RdaWriter::CreateMetadataJson(const ModelFrame& frame, uint32_t valid_count) {
    QuantRange qr = {frame.qmin, frame.qmax};
    if (frame.qmax <= frame.qmin) {
        qr = {0.0f, 100.0f};
    }
    
    // Grid frames name their own product. MRMS reflectivity borrows Level III
    // code 110, which is no longer in the product table, so a code lookup
    // wrote "unknown"; the MRMS format check then judged every stored frame
    // incompatible and purged all but the newest each cycle.
    const std::string product = !frame.product_name.empty()
                                    ? frame.product_name
                                    : std::string(GetProductCategory(frame.product_code));

    std::stringstream ss;
    ss << "{";
    ss << "\"s\":\"" << frame.station_id << "\",";
    ss << "\"p\":\"" << product << "\",";
    ss << "\"t\":\"" << frame.timestamp << "\",";
    ss << "\"f\":\"g\",";
    ss << "\"b\":" << (int)frame.storage_bits << ",";
    ss << std::defaultfloat << std::setprecision(6);
    ss << "\"clat\":" << frame.center_lat << ",";
    ss << "\"clon\":" << frame.center_lon << ",";
    ss << "\"nlat\":" << frame.nlat << ",";
    ss << "\"nlon\":" << frame.nlon << ",";
    ss << "\"lat_min\":" << frame.lat_min << ",";
    ss << "\"lat_max\":" << frame.lat_max << ",";
    ss << "\"lon_min\":" << frame.lon_min << ",";
    ss << "\"lon_max\":" << frame.lon_max << ",";
    ss << "\"lat_spacing\":" << frame.lat_spacing << ",";
    ss << "\"lon_spacing\":" << frame.lon_spacing << ",";
    ss << "\"level_mb\":" << frame.level_mb << ",";
    ss << "\"v\":" << valid_count << ",";
    ss << "\"qmin\":" << qr.min << ",";
    ss << "\"qmax\":" << qr.max;
    ss << "}";
    return ss.str();
}

} // namespace sci::l3
