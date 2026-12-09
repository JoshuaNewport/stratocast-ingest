#pragma once

#include "sci/l3/LevelIII_Types.h"
#include <string>
#include <vector>

namespace sci::l3 {

struct GridData {
    std::string station_id;
    std::string product_name;
    int16_t product_code;
    std::string timestamp;
    float center_lat;
    float center_lon;
    
    size_t nlat;
    size_t nlon;
    float lat_min;
    float lat_max;
    float lon_min;
    float lon_max;
    float lat_spacing;
    float lon_spacing;
    
    float level_mb;
    
    std::vector<double> values;
    
    float value_min;
    float value_max;
    
    GridData() : nlat(0), nlon(0), level_mb(0.0f), value_min(0.0f), value_max(100.0f) {}
};

class ModelRdaWriter {
public:
    static bool Write(const std::string& filename, 
                     const GridData& grid,
                     bool compress_16bit = true);
    
private:
    static void QuantizeGrid(const GridData& grid,
                            uint8_t storage_bits,
                            std::vector<uint16_t>& quantized);
    
    static std::string CreateMetadata(const GridData& grid,
                                     uint32_t valid_count,
                                     uint8_t storage_bits);
};

} // namespace sci::l3
