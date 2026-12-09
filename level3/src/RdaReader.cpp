#include "sci/l3/RdaReader.h"
#include <fstream>
#include <sstream>
#include <cstring>
#include <zlib.h>
#include <nlohmann/json.hpp>
#include <filesystem>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace sci::l3 {

bool RdaReader::Read(const std::string& filename, ModelFrame& frame) {
    gzFile file = gzopen(filename.c_str(), "rb");
    if (!file) {
        return false;
    }

    uint32_t metadata_size = 0;
    int bytes_read = gzread(file, &metadata_size, 4);
    if (bytes_read != 4 || metadata_size == 0 || metadata_size > 10000) {
        gzclose(file);
        return false;
    }

    std::vector<uint8_t> metadata_buf(metadata_size);
    bytes_read = gzread(file, metadata_buf.data(), metadata_size);
    if (bytes_read != (int)metadata_size) {
        gzclose(file);
        return false;
    }

    std::string metadata_str(metadata_buf.begin(), metadata_buf.end());
    json meta_json;
    try {
        meta_json = json::parse(metadata_str);
    } catch (...) {
        gzclose(file);
        return false;
    }

    frame.station_id = meta_json.value("s", "UNKNOWN");
    frame.product_name = meta_json.value("p", "unknown");
    frame.timestamp = meta_json.value("t", "");
    frame.center_lat = meta_json.value("clat", 0.0f);
    frame.center_lon = meta_json.value("clon", 0.0f);
    frame.nlat = meta_json.value("nlat", 0u);
    frame.nlon = meta_json.value("nlon", 0u);
    frame.lat_min = meta_json.value("lat_min", 0.0f);
    frame.lat_max = meta_json.value("lat_max", 0.0f);
    frame.lon_min = meta_json.value("lon_min", 0.0f);
    frame.lon_max = meta_json.value("lon_max", 0.0f);
    frame.lat_spacing = meta_json.value("lat_spacing", 0.0f);
    frame.lon_spacing = meta_json.value("lon_spacing", 0.0f);
    frame.level_mb = meta_json.value("level_mb", 0.0f);
    frame.qmin = meta_json.value("qmin", 0.0f);
    frame.qmax = meta_json.value("qmax", 100.0f);
    frame.storage_bits = meta_json.value("b", 8u);

    uint32_t total_cells = frame.nlat * frame.nlon;
    uint32_t bitmask_size = (total_cells + 7) / 8;

    std::vector<uint8_t> bitmask(bitmask_size);
    bytes_read = gzread(file, bitmask.data(), bitmask_size);
    if (bytes_read != (int)bitmask_size) {
        gzclose(file);
        return false;
    }

    frame.data.resize(total_cells);
    std::fill(frame.data.begin(), frame.data.end(), 1);

    std::vector<uint8_t> data_buf;
    uint8_t chunk[8192];
    while (true) {
        bytes_read = gzread(file, chunk, sizeof(chunk));
        if (bytes_read <= 0) break;
        data_buf.insert(data_buf.end(), chunk, chunk + bytes_read);
    }
    gzclose(file);

    uint32_t data_idx = 0;
    for (uint32_t i = 0; i < total_cells; ++i) {
        uint32_t byte_idx = i / 8;
        uint32_t bit_pos = 7 - (i % 8);
        bool has_data = (bitmask[byte_idx] & (1 << bit_pos)) != 0;

        if (has_data) {
            if (data_idx < data_buf.size()) {
                frame.data[i] = data_buf[data_idx++];
            }
        }
    }

    return true;
}

bool RdaReader::Read(const std::string& filename, RadarFrame& frame) {
    gzFile file = gzopen(filename.c_str(), "rb");
    if (!file) {
        return false;
    }

    uint32_t metadata_size = 0;
    int bytes_read = gzread(file, &metadata_size, 4);
    if (bytes_read != 4 || metadata_size == 0 || metadata_size > 10000) {
        gzclose(file);
        return false;
    }

    std::vector<uint8_t> metadata_buf(metadata_size);
    bytes_read = gzread(file, metadata_buf.data(), metadata_size);
    if (bytes_read != (int)metadata_size) {
        gzclose(file);
        return false;
    }

    std::string metadata_str(metadata_buf.begin(), metadata_buf.end());
    json meta_json;
    try {
        meta_json = json::parse(metadata_str);
    } catch (...) {
        gzclose(file);
        return false;
    }

    frame.station_id = meta_json.value("s", "UNKNOWN");
    frame.product_name = meta_json.value("p", "");
    frame.timestamp = meta_json.value("t", "");
    frame.elevation = meta_json.value("e", 0.0f);
    frame.ray_count = meta_json.value("r", 0u);
    frame.gate_count = meta_json.value("g", 0u);
    frame.gate_spacing = meta_json.value("gs", 1.0f);
    frame.first_gate_dist = meta_json.value("fg", 0.5f);
    frame.qmin = meta_json.value("qmin", 0.0f);
    frame.qmax = meta_json.value("qmax", 100.0f);
    frame.storage_bits = meta_json.value("b", 8u);

    uint32_t total_bins = frame.ray_count * frame.gate_count;
    uint32_t bitmask_size = (total_bins + 7) / 8;

    std::vector<uint8_t> bitmask(bitmask_size);
    bytes_read = gzread(file, bitmask.data(), bitmask_size);
    if (bytes_read != (int)bitmask_size) {
        gzclose(file);
        return false;
    }

    frame.data.resize(total_bins);
    std::fill(frame.data.begin(), frame.data.end(), 1);

    std::vector<uint8_t> data_buf;
    uint8_t chunk[8192];
    while (true) {
        bytes_read = gzread(file, chunk, sizeof(chunk));
        if (bytes_read <= 0) break;
        data_buf.insert(data_buf.end(), chunk, chunk + bytes_read);
    }
    gzclose(file);

    uint32_t data_idx = 0;
    for (uint32_t i = 0; i < total_bins; ++i) {
        uint32_t byte_idx = i / 8;
        uint32_t bit_pos = 7 - (i % 8);
        bool has_data = (bitmask[byte_idx] & (1 << bit_pos)) != 0;

        if (has_data) {
            if (data_idx < data_buf.size()) {
                frame.data[i] = data_buf[data_idx++];
            }
        }
    }

    return true;
}

ModelFrame* RdaReader::ReadTemperatureRDA(const std::string& model_data_dir,
                                         const std::string& model_code,
                                         const std::string& run_str,
                                         int forecast_hour) {
    char fh_buf[16];
    snprintf(fh_buf, sizeof(fh_buf), "%03d", forecast_hour);
    std::string fh_str(fh_buf);

    fs::path search_dir = fs::path(model_data_dir) / model_code / run_str / "rda" / "temperature";
    
    if (!fs::exists(search_dir)) {
        return nullptr;
    }

    std::string search_pattern = "f" + fh_str + "_surface_temp.RDA";
    
    try {
        for (const auto& entry : fs::directory_iterator(search_dir)) {
            if (entry.is_regular_file() && entry.path().filename().string() == search_pattern) {
                auto* frame = new ModelFrame();
                if (Read(entry.path().string(), *frame)) {
                    return frame;
                } else {
                    delete frame;
                    return nullptr;
                }
            }
        }
    } catch (...) {
        return nullptr;
    }

    return nullptr;
}

ModelFrame* RdaReader::ReadTemperatureRDAClosest(const std::string& model_data_dir,
                                                 const std::string& model_code,
                                                 const std::string& run_str,
                                                 const std::string& radar_timestamp) {
    fs::path search_dir = fs::path(model_data_dir) / model_code / run_str / "rda" / "temperature";
    
    if (!fs::exists(search_dir)) {
        return nullptr;
    }
    
    // Parse run_str as YYYYMMDD_HH to get model run time (e.g., "20261114_12")
    int run_year = 0, run_month = 0, run_day = 0, run_hour = 0;
    if (run_str.length() == 11 && run_str[8] == '_') {
        try {
            run_year = std::stoi(run_str.substr(0, 4));
            run_month = std::stoi(run_str.substr(4, 2));
            run_day = std::stoi(run_str.substr(6, 2));
            run_hour = std::stoi(run_str.substr(9, 2));
        } catch (...) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    
    // Parse radar_timestamp as YYYYMMDD_HHMMSS or YYYYMMDDHHMM
    int radar_year = 0, radar_month = 0, radar_day = 0, radar_hour = 0, radar_minute = 0;
    size_t us_pos = radar_timestamp.find('_');
    if (us_pos != std::string::npos && us_pos >= 8) {
        // Format: YYYYMMDD_HHMMSS
        try {
            radar_year = std::stoi(radar_timestamp.substr(0, 4));
            radar_month = std::stoi(radar_timestamp.substr(4, 2));
            radar_day = std::stoi(radar_timestamp.substr(6, 2));
            radar_hour = std::stoi(radar_timestamp.substr(us_pos + 1, 2));
            if (radar_timestamp.length() > us_pos + 3) {
                radar_minute = std::stoi(radar_timestamp.substr(us_pos + 3, 2));
            }
        } catch (...) {
            return nullptr;
        }
    } else if (radar_timestamp.length() >= 10) {
        // Format: YYYYMMDDHHMM
        try {
            radar_year = std::stoi(radar_timestamp.substr(0, 4));
            radar_month = std::stoi(radar_timestamp.substr(4, 2));
            radar_day = std::stoi(radar_timestamp.substr(6, 2));
            radar_hour = std::stoi(radar_timestamp.substr(8, 2));
            if (radar_timestamp.length() >= 12) {
                radar_minute = std::stoi(radar_timestamp.substr(10, 2));
            }
        } catch (...) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    
    // Simple time difference calculation (assumes same month/year for simplicity)
    int run_minutes = run_hour * 60;
    int radar_minutes = radar_hour * 60 + radar_minute;
    int diff_minutes = radar_minutes - run_minutes;
    
    if (diff_minutes < 0) {
        // Radar time is before model run; use F000
        diff_minutes = 0;
    }
    
    // Round to nearest hour for forecast hour
    int ideal_fh = (diff_minutes + 30) / 60;
    
    // Search for available forecast hours around the ideal time
    std::vector<int> available_fhs;
    try {
        for (const auto& entry : fs::directory_iterator(search_dir)) {
            if (!entry.is_regular_file()) continue;
            std::string fname = entry.path().filename().string();
            
            // Parse filename: "f000_surface_temp.RDA" or "f001_surface_temp.RDA"
            if (fname.find("_surface_temp.RDA") != std::string::npos) {
                std::string fh_str = fname.substr(0, fname.find("_"));
                // Remove leading 'f' if present
                if (!fh_str.empty() && fh_str[0] == 'f') {
                    fh_str = fh_str.substr(1);
                }
                try {
                    int fh = std::stoi(fh_str);
                    available_fhs.push_back(fh);
                } catch (...) {
                    continue;
                }
            }
        }
    } catch (...) {
        return nullptr;
    }
    
    if (available_fhs.empty()) {
        return nullptr;
    }
    
    // Sort and find closest
    std::sort(available_fhs.begin(), available_fhs.end());
    
    int best_fh = available_fhs[0];
    int best_distance = std::abs(available_fhs[0] - ideal_fh);
    
    for (int fh : available_fhs) {
        int distance = std::abs(fh - ideal_fh);
        if (distance < best_distance) {
            best_distance = distance;
            best_fh = fh;
        }
    }
    
    // Load the best matching forecast hour
    return ReadTemperatureRDA(model_data_dir, model_code, run_str, best_fh);
}

ModelFrame* RdaReader::FindAndLoadTemperatureRDA(const std::string& model_data_dir,
                                                 const std::string& model_code,
                                                 const std::string& radar_timestamp) {
    fs::path model_path = fs::path(model_data_dir) / model_code;
    
    if (!fs::exists(model_path)) {
        return nullptr;
    }
    
    // Parse radar timestamp to get date (YYYYMMDD_HHMMSS or YYYYMMDDHHMM format)
    int radar_year = 0, radar_month = 0, radar_day = 0, radar_hour = 0;
    size_t underscore_pos = radar_timestamp.find('_');
    if (underscore_pos != std::string::npos && underscore_pos >= 8) {
        // Format: YYYYMMDD_HHMMSS
        try {
            radar_year = std::stoi(radar_timestamp.substr(0, 4));
            radar_month = std::stoi(radar_timestamp.substr(4, 2));
            radar_day = std::stoi(radar_timestamp.substr(6, 2));
            radar_hour = std::stoi(radar_timestamp.substr(underscore_pos + 1, 2));
        } catch (...) {
            return nullptr;
        }
    } else if (radar_timestamp.length() >= 10) {
        // Format: YYYYMMDDHHMM
        try {
            radar_year = std::stoi(radar_timestamp.substr(0, 4));
            radar_month = std::stoi(radar_timestamp.substr(4, 2));
            radar_day = std::stoi(radar_timestamp.substr(6, 2));
            radar_hour = std::stoi(radar_timestamp.substr(8, 2));
        } catch (...) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    
    // Search for run directories and find the best match
    // Look for directories like YYYYMMDD_HH (e.g., 20261114_12)
    std::vector<std::string> candidate_runs;
    
    try {
        for (const auto& entry : fs::directory_iterator(model_path)) {
            if (!entry.is_directory()) continue;
            std::string dir_name = entry.path().filename().string();
            
            // Check if it looks like a run directory (YYYYMMDD_HH format, 11 chars)
            if (dir_name.length() == 11 && dir_name[8] == '_') {
                try {
                    int run_year = std::stoi(dir_name.substr(0, 4));
                    int run_month = std::stoi(dir_name.substr(4, 2));
                    int run_day = std::stoi(dir_name.substr(6, 2));
                    int run_hour = std::stoi(dir_name.substr(9, 2));
                    
                    // Only consider runs from the same day or previous day
                    if ((run_year == radar_year && run_month == radar_month && run_day == radar_day) ||
                        (run_year == radar_year && run_month == radar_month && run_day == radar_day - 1)) {
                        candidate_runs.push_back(dir_name);
                    }
                } catch (...) {
                    continue;
                }
            }
        }
    } catch (...) {
        return nullptr;
    }
    
    if (candidate_runs.empty()) {
        return nullptr;
    }
    
    // Sort by run directory name (which sorts by time)
    std::sort(candidate_runs.rbegin(), candidate_runs.rend());
    
    // Try each candidate run, starting with the most recent
    for (const auto& run_str : candidate_runs) {
        ModelFrame* result = ReadTemperatureRDAClosest(model_data_dir, model_code, run_str, radar_timestamp);
        if (result) {
            return result;
        }
    }
    
    return nullptr;
}

} // namespace sci::l3
