#pragma once

#include "sci/l3/LevelIII_Types.h"
#include <string>
#include <vector>

namespace sci::l3 {

class RdaWriter {
public:
    static bool Write(const std::string& filename, const RadarFrame& frame);
    static bool Write(const std::string& filename, const ModelFrame& frame);
    static bool WriteFeature(const std::string& filename, const FeatureFrame& frame);

private:
    static std::string CreateMetadataJson(const RadarFrame& frame, uint32_t valid_count);
    static std::string CreateMetadataJson(const ModelFrame& frame, uint32_t valid_count);
};

} // namespace sci::l3
