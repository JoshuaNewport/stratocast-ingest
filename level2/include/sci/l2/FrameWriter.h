#pragma once

#include <cstddef>
#include <functional>
#include <string>

#include "sci/l2/FrameStorageManager.h"
#include "sci/l2/RadarFrame.h"

namespace sci::l2 {

struct FrameWriteResult {
    std::size_t tilts = 0;  // tilt .RDA files written
    bool volume = false;    // volumetric.RDA written
};

/**
 * Write one parsed Level II moment as .RDA frames: one file per tilt and one
 * volumetric file. Shared by stratocast-l2 and l2-convert.
 *
 * - One sweep per tilt (most gates of this moment, earliest on ties), so
 *   split cuts and SAILS repeats are never merged across scan times.
 * - Velocity sweeps are dealiased (region-based, see Dealias.h).
 * - Values are stored 16-bit with qmin/qmax in the metadata.
 */
FrameWriteResult write_rda_frames(FrameStorageManager& storage, const RadarFrame& frame,
                                  const std::string& station, const std::string& product,
                                  const std::string& timestamp, bool save_tilts, bool save_volume,
                                  const std::function<bool()>& should_stop = {});

} // namespace sci::l2
