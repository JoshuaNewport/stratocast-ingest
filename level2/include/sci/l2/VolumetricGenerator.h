#pragma once

#include "sci/l2/RadarFrame.h"

namespace sci::l2 {

class VolumetricGenerator {
public:
    static void generate_volumetric_3d(RadarFrame& frame);
};

} // namespace sci::l2
