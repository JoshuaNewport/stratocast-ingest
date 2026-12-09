#pragma once

#include "sci/l3/LevelIII_Types.h"
#include <string>
#include <memory>

namespace sci::l3 {

class RdaReader {
public:
    static bool Read(const std::string& filename, RadarFrame& frame);
    static bool Read(const std::string& filename, ModelFrame& frame);
    
    static ModelFrame* ReadTemperatureRDA(const std::string& model_data_dir,
                                         const std::string& model_code,
                                         const std::string& run_str,
                                         int forecast_hour);
    
    static ModelFrame* ReadTemperatureRDAClosest(const std::string& model_data_dir,
                                                 const std::string& model_code,
                                                 const std::string& run_str,
                                                 const std::string& radar_timestamp);
    
    static ModelFrame* FindAndLoadTemperatureRDA(const std::string& model_data_dir,
                                                 const std::string& model_code,
                                                 const std::string& radar_timestamp);
};

} // namespace sci::l3
